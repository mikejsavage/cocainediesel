#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/fs.h"
#include "qcommon/string.h"
#include "qcommon/hash.h"
#include "gameshared/cdmap.h"
#include "gameshared/editor_materials.h"
#include "gameshared/q_math.h"
#include "gameshared/q_shared.h"

#include "meshoptimizer/meshoptimizer.h"

#include "nanosort/nanosort.hpp"

#include "zstd/zstd.h"

// include these last so initializer_list.h doesn't blow up
#include "parsing.h"
#include <vector>

static void LogDebugInstructions() {
	static bool done_once = false;
	if( !done_once ) {
		printf( "You can jump to the broken brushes listed below by doing:\n" );
		printf( "Radiant: Misc > Find Brush...\n" );
		printf( "TrenchBroom: Edit > Select by Line Number\n" );
	}
	done_once = true;
}

struct InterleavedMapVertex {
	Vec3 position;
	Vec3 normal;
	Vec2 uv;
};

template< typename T >
Span< const T > VectorToSpan( const std::vector< T > & v ) {
	return Span< const T >( v.data(), v.size() );
}

struct CompiledMesh {
	u64 material = 0;
	std::vector< InterleavedMapVertex > vertices;
	std::vector< u32 > indices;
};

struct CompiledKDTree {
	MinMax3 bounds;
	SolidBits solidity;
	std::vector< MapBrush > brushes;
	std::vector< Plane > planes;

	std::vector< MapKDTreeNode > nodes;
	std::vector< u32 > brush_indices;
};

struct CompiledEntity {
	std::vector< CompiledMesh > render_geometry;
	CompiledKDTree collision_geometry;
	std::vector< ParsedKeyValue > key_values;
};

static bool PlaneFrom3Points( Plane * plane, Vec3 a, Vec3 b, Vec3 c ) {
	Vec3 ab = b - a;
	Vec3 ac = c - a;

	Vec3 normal = SafeNormalize( Cross( ac, ab ) );
	if( normal == Vec3( 0.0f ) )
		return false;

	plane->normal = normal;
	plane->distance = Dot( a, normal );

	return true;
}

static Optional< Vec3 > Intersect3Planes( Plane plane1, Plane plane2, Plane plane3 ) {
	constexpr float epsilon = 0.001f;

	Vec3 n2xn3 = Cross( plane2.normal, plane3.normal );
	float n1_n2xn3 = Dot( plane1.normal, n2xn3 );

	if( Abs( n1_n2xn3 ) < epsilon )
		return NONE;

	Vec3 n3xn1 = Cross( plane3.normal, plane1.normal );
	Vec3 n1xn2 = Cross( plane1.normal, plane2.normal );

	return ( plane1.distance * n2xn3 + plane2.distance * n3xn1 + plane3.distance * n1xn2 ) / n1_n2xn3;
}

static float ULP( float x ) {
	x = Abs( x );
	return bit_cast< float >( bit_cast< uint32_t >( x ) + 1 ) - x;
}

static bool PointInsideBrush( Span< const Plane > planes, Vec3 p ) {
	// NOTE(mike 20261211): 64 is an overestimate of the number of float ops in Intersect3Planes
	// this has been fuzzed
	float intersection_tolerance = ( Abs( p.x ) + Abs( p.y ) + Abs( p.z ) ) * 64.0f * ULP( 1.0f );
	float absmax_p = Max2( Abs( p.x ), Max2( Abs( p.y ), Abs( p.z ) ) );
	for( Plane plane : planes ) {
		float dot = Dot( p, plane.normal );
		float dot_tolerance = ULP( dot ) + ULP( plane.distance ) + 1.5f * ULP( absmax_p );
		if( dot - plane.distance > intersection_tolerance + dot_tolerance ) {
			return false;
		}
	}

	return true;
}

static Vec2 ProjectFaceVert( Vec3 centroid, Vec3 tangent, Vec3 bitangent, Vec3 p ) {
	Vec3 d = p - centroid;
	return Vec2( Dot( d, tangent ), Dot( d, bitangent ) );
}

static std::vector< Vec3 > BrushFaceToHull( Span< const Plane > brush, size_t face ) {
	// generate a set of candidate points
	std::vector< Vec3 > points;
	for( size_t i = 0; i < brush.n; i++ ) {
		if( i == face )
			continue;

		for( size_t j = i + 1; j < brush.n; j++ ) {
			if( j == face )
				continue;

			Optional< Vec3 > p = Intersect3Planes( brush[ face ], brush[ i ], brush[ j ] );
			if( !p.exists )
				continue;

			if( !PointInsideBrush( brush, p.value ) )
				continue;

			points.push_back( p.value );
		}
	}

	// figure out some ordering
	Vec3 centroid = Vec3( 0.0f );
	for( Vec3 p : points ) {
		centroid += p;
	}
	centroid /= points.size();

	Vec3 tangent, bitangent;
	OrthonormalBasis( brush[ face ].normal, &tangent, &bitangent );

	struct SortedPoint {
		Vec3 p;
		float theta;
	};

	std::vector< SortedPoint > projected_points;
	for( Vec3 p : points ) {
		Vec2 projected = ProjectFaceVert( centroid, tangent, bitangent, p );
		projected_points.push_back( { p, atan2f( projected.y, projected.x ) } );
	}

	nanosort( projected_points.begin(), projected_points.end(), []( const SortedPoint & a, const SortedPoint & b ) {
		return a.theta < b.theta;
	} );

	std::vector< Vec3 > sorted_points;
	for( SortedPoint p : projected_points ) {
		sorted_points.push_back( p.p );
	}

	return sorted_points;
}

struct PlaneAndUVProjection {
	Plane plane;
	Mat3x4 uv_from_world;
};

static Mat3x4 CreateQ3FaceBasis( Vec3 normal ) {
	// from NetRadiant-custom, see ComputeAxisBase
	constexpr float epsilon = 1e-6f;

	Vec3 s, t;
	if( NearlyEqual( normal.x, 0.0f, epsilon ) && NearlyEqual( normal.y, 0.0f, epsilon ) ) {
		s = Vec3( 0.0f, 1.0f, 0.0f );
		t = Vec3( normal.z > 0.0f ? 1.0f : -1.0f, 0.0f, 0.0f );
	}
	else {
		s = Normalize( Cross( Vec3( 0.0f, 0.0f, 1.0f ), normal ) );
		t = -Cross( normal, s );
	}

	return Mat3x4(
		s.x, s.y, s.z, 0.0f,
		t.x, t.y, t.z, 0.0f,
		normal.x, normal.y, normal.z, 0.0f
	);
}

static std::vector< CompiledMesh > BrushToCompiledMeshes( const ParsedBrush & brush, bool extend_void_verts ) {
	// convert 3 verts to planes
	std::vector< Plane > planes;
	for( const ParsedBrushFace & face : brush.faces ) {
		Plane plane;
		if( !PlaneFrom3Points( &plane, face.plane[ 0 ], face.plane[ 1 ], face.plane[ 2 ] ) ) {
			LogDebugInstructions();
			Fatal( "[entity %zu brush %zu/line %zu] Has a non-planar face", brush.entity_id, brush.id, brush.line_number );
		}
		planes.push_back( plane );
	}

	// triangulate faces
	std::vector< CompiledMesh > face_meshes;
	for( size_t i = 0; i < planes.size(); i++ ) {
		CompiledMesh material_mesh;
		material_mesh.material = brush.faces[ i ].material_hash;
		Assert( material_mesh.material != 0 );

		const EditorMaterial * editor_material = FindEditorMaterial( StringHash( material_mesh.material ) );
		if( editor_material != NULL && !editor_material->visible )
			continue;

		std::vector< Vec3 > hull = BrushFaceToHull( VectorToSpan( planes ), i );
		Vec3 normal = planes[ i ].normal;

		Mat3x4 uv_from_world = brush.faces[ i ].uv_basis_transform * CreateQ3FaceBasis( normal );

		for( Vec3 position : hull ) {
			Vec2 uv = ( uv_from_world * Vec4( position, 1.0f ) ).xy();
			InterleavedMapVertex v = { position, normal, uv };
			if( extend_void_verts && v.position.z <= -1024.0f ) {
				v.position.z = -999999.0f;
			}
			material_mesh.vertices.push_back( v );
		}

		if( material_mesh.vertices.size() < 3 ) {
			LogDebugInstructions();
			printf( "[entity %zu brush %zu/line %zu] Triangulation failed, if the brush is mega huge it ran into precision issues. Your map will have a hole in it\n", brush.entity_id, brush.id, brush.line_number );
			continue;
		}

		for( size_t j = 0; j < material_mesh.vertices.size() - 2; j++ ) {
			material_mesh.indices.push_back( 0 );
			material_mesh.indices.push_back( j + 1 );
			material_mesh.indices.push_back( j + 2 );
		}

		face_meshes.push_back( material_mesh );
	}

	return face_meshes;
}

struct CandidatePlane {
	float distance;
	u32 brush_id;
	bool start_edge;
};

struct CandidatePlanes {
	std::vector< CandidatePlane > axes[ 3 ];
};

static int MaxAxis( MinMax3 bounds ) {
	Vec3 dims = bounds.maxs - bounds.mins;
	if( dims.x > dims.y && dims.x > dims.z )
		return 0;
	return dims.y > dims.z ? 1 : 2;
}

static float SurfaceArea( MinMax3 bounds ) {
	Vec3 dims = bounds.maxs - bounds.mins;
	return 2.0f * ( dims.x * dims.y + dims.x * dims.z + dims.y * dims.z );
}

static CandidatePlanes BuildCandidatePlanes( Span< const u32 > brush_ids, Span< const MinMax3 > brush_bounds ) {
	TracyZoneScoped;

	CandidatePlanes planes;

#if TRACY_ENABLE
	constexpr const char * zone_labels[ 3 ] = { "X", "Y", "Z" };
#endif

	for( int i = 0; i < 3; i++ ) {
		TracyZoneScopedN( zone_labels[ i ] );

		std::vector< CandidatePlane > & axis = planes.axes[ i ];
		axis.reserve( brush_ids.n * 2 );

		for( u32 brush_id : brush_ids ) {
			axis.push_back( { brush_bounds[ brush_id ].mins[ i ], brush_id, true } );
			axis.push_back( { brush_bounds[ brush_id ].maxs[ i ], brush_id, false } );
		}

		{
			TracyZoneScopedN( "Sort" );
			nanosort( axis.begin(), axis.end(), []( const CandidatePlane & a, const CandidatePlane & b ) {
				if( a.distance == b.distance )
					return a.start_edge < b.start_edge;
				return a.distance < b.distance;
			} );
		}
	}

	return planes;
}

static void SplitBounds( MinMax3 bounds, int axis, float distance, MinMax3 * below, MinMax3 * above ) {
	*below = bounds;
	*above = bounds;

	below->maxs[ axis ] = distance;
	above->mins[ axis ] = distance;
}

static u32 MakeLeaf( CompiledKDTree * tree, Span< const u32 > brush_ids ) {
	TracyZoneScoped;

	MapKDTreeNode leaf;
	leaf.leaf.is_leaf = 3;
	leaf.leaf.first_brush = tree->brush_indices.size();
	leaf.leaf.num_brushes = checked_cast< u16 >( brush_ids.n );

	for( u32 brush_id : brush_ids ) {
		tree->brush_indices.push_back( brush_id );
	}

	tree->nodes.push_back( leaf );
	return tree->nodes.size() - 1;
}

static u32 BuildKDTreeRecursive( CompiledKDTree * tree, Span< const u32 > brush_ids, Span< const MinMax3 > brush_bounds, CandidatePlanes candidate_planes, MinMax3 node_bounds, u32 max_depth ) {
	/*
	 * this is copied from Physically Based Rendering
	 * https://pbr-book.org/3ed-2018/Primitives_and_Intersection_Acceleration/Kd-Tree_Accelerator
	 */

	TracyZoneScoped;

	if( brush_ids.n <= 1 || max_depth == 0 ) {
		return MakeLeaf( tree, brush_ids );
	}

	int best_axis = 0;
	size_t best_plane = 0;

	float node_surface_area = SurfaceArea( node_bounds );

	{
		TracyZoneScopedN( "Find best split" );

		Optional< float > best_cost = NONE;

		for( int i = 0; i < 3; i++ ) {
			int axis = ( MaxAxis( node_bounds ) + i ) % 3;

			size_t num_below = 0;
			size_t num_above = brush_ids.n;

			for( size_t j = 0; j < candidate_planes.axes[ axis ].size(); j++ ) {
				const CandidatePlane & plane = candidate_planes.axes[ axis ][ j ];

				if( !plane.start_edge ) {
					num_above--;
				}

				if( plane.distance > node_bounds.mins[ axis ] && plane.distance < node_bounds.maxs[ axis ] ) {
					MinMax3 below_bounds, above_bounds;
					SplitBounds( node_bounds, axis, plane.distance, &below_bounds, &above_bounds );

					float frac_below = SurfaceArea( below_bounds ) / node_surface_area;
					float frac_above = SurfaceArea( above_bounds ) / node_surface_area;

					float empty_bonus = num_below == 0 || num_above == 0 ? 0.5f : 1.0f;

					constexpr float traversal_cost = 1.0f;
					constexpr float intersect_cost = 80.0f;
					float cost = traversal_cost + intersect_cost * empty_bonus * ( frac_below * num_below + frac_above * num_above );

					if( !best_cost.exists || cost < *best_cost ) {
						best_cost = cost;
						best_axis = axis;
						best_plane = j;
					}
				}

				if( plane.start_edge ) {
					num_below++;
				}
			}

			if( best_cost.exists ) {
				break;
			}
		}

		if( !best_cost.exists ) {
			return MakeLeaf( tree, brush_ids );
		}
	}

	// make node
	float distance = candidate_planes.axes[ best_axis ][ best_plane ].distance;

	MapKDTreeNode node;
	node.node.is_leaf_and_splitting_plane_axis = best_axis;
	node.node.splitting_plane_distance = distance;

	std::vector< u32 > below_brush_ids;
	std::vector< u32 > above_brush_ids;

	{
		TracyZoneScopedN( "Classify above/below" );

		for( size_t i = 0; i < best_plane; i++ ) {
			if( candidate_planes.axes[ best_axis ][ i ].start_edge ) {
				below_brush_ids.push_back( candidate_planes.axes[ best_axis ][ i ].brush_id );
			}
		}

		for( size_t i = best_plane + 1; i < candidate_planes.axes[ best_axis ].size(); i++ ) {
			if( !candidate_planes.axes[ best_axis ][ i ].start_edge ) {
				above_brush_ids.push_back( candidate_planes.axes[ best_axis ][ i ].brush_id );
			}
		}
	}

	CandidatePlanes below_planes;
	CandidatePlanes above_planes;
	{
		TracyZoneScopedN( "Split candidate planes" );

		for( int i = 0; i < 3; i++ ) {
			std::vector< CandidatePlane > & axis_below = below_planes.axes[ i ];
			std::vector< CandidatePlane > & axis_above = above_planes.axes[ i ];

			for( size_t j = 0; j < candidate_planes.axes[ i ].size(); j++ ) {
				CandidatePlane & plane = candidate_planes.axes[ i ][ j ];
				const MinMax3 & curr_brush_bounds = brush_bounds[ plane.brush_id ];

				if( curr_brush_bounds.mins[ best_axis ] < distance )
					axis_below.push_back( plane );
				if( curr_brush_bounds.maxs[ best_axis ] > distance )
					axis_above.push_back( plane );
			}

			below_planes.axes[ i ] = axis_below;
			above_planes.axes[ i ] = axis_above;
		}
	}

	MinMax3 below_bounds, above_bounds;
	SplitBounds( node_bounds, best_axis, distance, &below_bounds, &above_bounds );

	u32 node_id = checked_cast< u32 >( tree->nodes.size() );
	tree->nodes.push_back( MapKDTreeNode() );

	BuildKDTreeRecursive( tree, VectorToSpan( below_brush_ids ), brush_bounds, below_planes, below_bounds, max_depth - 1 );
	node.node.front_child = BuildKDTreeRecursive( tree, VectorToSpan( above_brush_ids ), brush_bounds, above_planes, above_bounds, max_depth - 1 );

	tree->nodes[ node_id ] = node;

	return node_id;
}

static void BuildKDTree( CompiledKDTree * tree, Span< const MinMax3 > brush_bounds ) {
	TracyZoneScoped;

	MinMax3 tree_bounds = MinMax3::Empty();
	for( const MinMax3 & bounds : brush_bounds ) {
		tree_bounds = Union( bounds, tree_bounds );
	}

	u32 max_depth = roundf( 8.0f + 1.3f * Log2( brush_bounds.n ) );

	std::vector< u32 > brush_ids;
	for( u32 i = 0; i < checked_cast< u32 >( brush_bounds.n ); i++ ) {
		brush_ids.push_back( i );
	}

	CandidatePlanes candidate_planes = BuildCandidatePlanes( VectorToSpan( brush_ids ), brush_bounds );

	BuildKDTreeRecursive( tree, VectorToSpan( brush_ids ), brush_bounds, candidate_planes, tree_bounds, max_depth );
}

static CompiledMesh MergeMeshes( Span< const CompiledMesh > meshes ) {
	CompiledMesh merged;
	merged.material = meshes[ 0 ].material;

	for( const CompiledMesh & mesh : meshes ) {
		size_t base_vertex = merged.vertices.size();
		for( InterleavedMapVertex v : mesh.vertices ) {
			merged.vertices.push_back( v );
		}
		for( u32 idx : mesh.indices ) {
			merged.indices.push_back( idx + base_vertex );
		}
	}

	return merged;
}

static std::vector< CompiledMesh > GenerateRenderGeometry( const ParsedEntity & entity, bool extend_void_verts ) {
	TracyZoneScoped;

	std::vector< CompiledMesh > face_meshes;
	for( const ParsedBrush & brush : entity.brushes ) {
		std::vector< CompiledMesh > brush_meshes = BrushToCompiledMeshes( brush, extend_void_verts );
		for( const CompiledMesh & mesh : brush_meshes ) {
			face_meshes.push_back( mesh );
		}
	}

	nanosort( face_meshes.begin(), face_meshes.end(), []( const CompiledMesh & a, const CompiledMesh & b ) {
		return a.material < b.material;
	} );

	CompiledMesh dummy_mesh = { };
	face_meshes.push_back( dummy_mesh );

	std::vector< CompiledMesh > merged_meshes;
	size_t material_start_index = 0;

	for( size_t i = 1; i < face_meshes.size(); i++ ) {
		if( face_meshes[ i ].material == face_meshes[ material_start_index ].material )
			continue;

		Span< const CompiledMesh > meshes_with_the_same_material( &face_meshes[ material_start_index ], i - material_start_index );
		CompiledMesh merged = MergeMeshes( meshes_with_the_same_material );
		if( merged.indices.size() > 0 ) {
			merged_meshes.push_back( merged );
		}

		material_start_index = i;
	}

	std::vector< CompiledMesh > optimized_meshes;
	for( const CompiledMesh & merged : merged_meshes ) {
		TracyZoneScopedN( "meshopt" );

		std::vector< u32 > remap( merged.indices.size() );
		size_t unique_verts = meshopt_generateVertexRemap( remap.data(),
			merged.indices.data(), merged.indices.size(),
			merged.vertices.data(), merged.vertices.size(), sizeof( InterleavedMapVertex ) );

		CompiledMesh optimized = { .material = merged.material };
		optimized.vertices.resize( unique_verts );
		optimized.indices.resize( merged.indices.size() );

		InterleavedMapVertex * vertices = optimized.vertices.data();
		size_t num_vertices = optimized.vertices.size();
		u32 * indices = optimized.indices.data();
		size_t num_indices = optimized.indices.size();

		{ TracyZoneScopedN( "meshopt_remapVertexBuffer" ); meshopt_remapVertexBuffer( vertices, merged.vertices.data(), merged.vertices.size(), sizeof( InterleavedMapVertex ), remap.data() ); }
		{ TracyZoneScopedN( "meshopt_remapIndexBuffer" ); meshopt_remapIndexBuffer( indices, merged.indices.data(), merged.indices.size(), remap.data() ); }
		// optimizeVertexCache is extremely slow so don't bother
		// { TracyZoneScopedN( "meshopt_optimizeVertexCache" ); meshopt_optimizeVertexCache( indices, indices, num_indices, num_vertices ); }
		{ TracyZoneScopedN( "meshopt_optimizeOverdraw" ); meshopt_optimizeOverdraw( indices, indices, num_indices, &vertices[ 0 ].position.x, num_vertices, sizeof( InterleavedMapVertex ), 1.05f ); }
		{ TracyZoneScopedN( "meshopt_optimizeVertexFetch" ); meshopt_optimizeVertexFetch( vertices, indices, num_indices, vertices, num_vertices, sizeof( InterleavedMapVertex ) ); }

		optimized_meshes.push_back( optimized );
	}

	return optimized_meshes;
}

static bool IsNearlyAxial( Vec3 v ) {
	for( int i = 0; i < 3; i++ ) {
		if( NearlyEqual( Abs( v[ i ] ), 1.0f ) ) {
			return true;
		}
	}

	return false;
}

static CompiledKDTree GenerateCollisionGeometry( const ParsedEntity & entity ) {
	TracyZoneScoped;

	CompiledKDTree kd_tree = {
		.bounds = MinMax3::Empty(),
		.solidity = Solid_NotSolid,
	};

	if( entity.brushes.size() == 0 ) {
		return kd_tree;
	}

	std::vector< MinMax3 > brush_bounds;

	for( const ParsedBrush & brush : entity.brushes ) {
		// convert triple-vert planes to normal-distance planes
		const EditorMaterial * editor_material = NULL;
		std::vector< Plane > planes;
		for( const ParsedBrushFace & face : brush.faces ) {
			Plane plane;
			if( !PlaneFrom3Points( &plane, face.plane[ 0 ], face.plane[ 1 ], face.plane[ 2 ] ) ) {
				LogDebugInstructions();
				Fatal( "[entity %zu brush %zu/line %zu] Has a non-planar face", brush.entity_id, brush.id, brush.line_number );
			}

			const EditorMaterial * plane_material = FindEditorMaterial( StringHash( face.material_hash ) );
			if( editor_material != NULL && editor_material != plane_material ) {
				LogDebugInstructions();
				printf( "[entity %zu brush %zu/line %zu] Has inconsistent materials\n", brush.entity_id, brush.id, brush.line_number );
			}
			editor_material = plane_material;

			planes.push_back( plane );
		}

		// compute brush bounds
		MinMax3 bounds = MinMax3::Empty();
		for( size_t i = 0; i < planes.size(); i++ ) {
			std::vector< Vec3 > points = BrushFaceToHull( VectorToSpan( planes ), i );
			for( Vec3 p : points ) {
				bounds = Union( bounds, p );
			}
		}
		brush_bounds.push_back( bounds );

		// make MapBrush
		SolidBits solidity = editor_material == NULL ? FindEditorMaterial( "clip" )->solidity : editor_material->solidity;
		MapBrush map_brush = {
			.bounds = bounds,
			.first_plane = checked_cast< u16 >( kd_tree.planes.size() ),
			.solidity = solidity,
		};

		size_t num_planes = 0;

		// add non-axial planes
		for( Plane plane : planes ) {
			if( !IsNearlyAxial( plane.normal ) ) {
				kd_tree.planes.push_back( plane );
				num_planes++;
			}
		}

		// add axial bevel planes
		for( int i = 0; i < 6; i++ ) {
			Plane plane = { };
			float sign = i % 2 == 0 ? -1.0f : 1.0f;
			plane.normal[ i / 2 ] = sign;
			plane.distance = sign * ( i % 2 == 0 ? bounds.mins : bounds.maxs )[ i / 2 ];

			kd_tree.planes.push_back( plane );

			num_planes++;
		}

		map_brush.num_planes = checked_cast< u8 >( num_planes );

		kd_tree.brushes.push_back( map_brush );
		kd_tree.bounds = Union( kd_tree.bounds, bounds );
		kd_tree.solidity = kd_tree.solidity | map_brush.solidity;
	}

	BuildKDTree( &kd_tree, VectorToSpan( brush_bounds ) );

	return kd_tree;
}

static void WriteFileOrComplain( ArenaAllocator * arena, const char * path, const void * data, size_t len ) {
	if( WriteFile( arena, path, data, len ) ) {
		printf( "Wrote %s\n", path );
	}
	else {
		char * msg = ( *arena )( "Can't write {}", path );
		perror( msg );
	}
}

static constexpr const char * section_names[] = {
	"Source",

	"Entities",
	"EntityData",
	"EntityKeyValues",

	"Models",

	"Nodes",
	"Brushes",
	"BrushIndices",
	"BrushPlanes",

	"Meshes",
	"VertexPositions",
	"Vertices",
	"VertexIndices",
};
static_assert( ARRAY_COUNT( section_names ) == MapSection_Count );

template< typename T >
void Pack( DynamicArray< u8 > & packed, MapHeader * header, MapSectionType section, Span< const T > data, size_t * last_alignment ) {
	Assert( packed.size() % alignof( T ) == 0 );
	Assert( alignof( T ) <= *last_alignment );
	*last_alignment = alignof( T );

	if( data.n > 0 ) {
		size_t offset = packed.extend( data.num_bytes() );
		memcpy( &packed[ offset ], data.ptr, data.num_bytes() );

		header->sections[ section ].offset = checked_cast< u32 >( offset );
		header->sections[ section ].size = checked_cast< u32 >( data.num_bytes() );
	}

	ggprint( "{-20} {.2}MB {}\n", section_names[ section ], data.num_bytes() / 1000.0f / 1000.0f, data.n );
}

static void WriteCDMap( ArenaAllocator * arena, const char * path, Span< const char > src, const MapData * map, bool compress ) {
	TracyZoneScoped;

	DynamicArray< u8 > packed( arena );

	MapHeader header = { };
	strcpy( header.magic, "cdmap" );
	header.format_version = CDMAP_FORMAT_VERSION;

	packed.extend( sizeof( header ) );
	memset( packed.ptr(), 0, packed.size() ); // zero out padding bytes

	size_t last_alignment = alignof( MapHeader );
	Pack( packed, &header, MapSection_Meshes, map->meshes, &last_alignment );
	Pack( packed, &header, MapSection_Entities, map->entities, &last_alignment );
	Pack( packed, &header, MapSection_EntityKeyValues, map->entity_kvs, &last_alignment );
	Pack( packed, &header, MapSection_Models, map->models, &last_alignment );
	Pack( packed, &header, MapSection_Nodes, map->nodes, &last_alignment );
	Pack( packed, &header, MapSection_BrushPlanes, map->brush_planes, &last_alignment );
	Pack( packed, &header, MapSection_VertexPositions, map->vertex_positions, &last_alignment );
	Pack( packed, &header, MapSection_Vertices, map->vertices, &last_alignment );
	Pack( packed, &header, MapSection_VertexIndices, map->vertex_indices, &last_alignment );
	Pack( packed, &header, MapSection_BrushIndices, map->brush_indices, &last_alignment );
	Pack( packed, &header, MapSection_Brushes, map->brushes, &last_alignment );
	Pack( packed, &header, MapSection_Source, src, &last_alignment );
	Pack( packed, &header, MapSection_EntityData, map->entity_data, &last_alignment );

	memcpy( packed.ptr(), &header, sizeof( header ) );

	if( !compress ) {
		WriteFileOrComplain( arena, path, packed.ptr(), packed.num_bytes() );
	}
	else {
		TracyZoneScopedN( "ZSTD_compress" );

		size_t compressed_max_size = ZSTD_compressBound( packed.size() );
		u8 * compressed = AllocMany< u8 >( arena, compressed_max_size );
		size_t compressed_size = ZSTD_compress( compressed, compressed_max_size, packed.ptr(), packed.size(), ZSTD_maxCLevel() );
		if( ZSTD_isError( compressed_size ) ) {
			Fatal( "Compression failed: %s", ZSTD_getErrorName( compressed_size ) );
		}

		WriteFileOrComplain( arena, ( *arena )( "{}.zst", path ), compressed, compressed_size );
	}
}

static void WriteObj( ArenaAllocator * arena, const char * path, const MapData * map ) {
	DynamicString obj( arena );

	const MapModel * model = &map->models[ 0 ];

	for( size_t i = 0; i < map->vertex_positions.n; i++ ) {
		Vec3 p = map->vertex_positions[ i ];
		Vec3 n = map->vertices[ i ].normal;

		// note the Z-up to Y-up/left to right handedness transforms
		obj.append( "v {} {} {}\n", -p.x, p.z, p.y );
		obj.append( "vn {} {} {}\n", -n.x, n.z, n.y );
	}

	for( u32 i = 0; i < model->num_meshes; i++ ) {
		const MapMesh * mesh = &map->meshes[ i + model->first_mesh ];

		for( u32 j = 0; j < mesh->num_vertices; j += 3 ) {
			obj.append( "f {}//{} {}//{} {}//{}\n",
				map->vertex_indices[ j + 0 + mesh->first_vertex_index ] + 1,
				map->vertex_indices[ j + 0 + mesh->first_vertex_index ] + 1,
				map->vertex_indices[ j + 1 + mesh->first_vertex_index ] + 1,
				map->vertex_indices[ j + 1 + mesh->first_vertex_index ] + 1,
				map->vertex_indices[ j + 2 + mesh->first_vertex_index ] + 1,
				map->vertex_indices[ j + 2 + mesh->first_vertex_index ] + 1
			);
		}
	}

	WriteFileOrComplain( arena, path, obj.c_str(), obj.length() );
}

static Span< const char > GetKey( Span< const ParsedKeyValue > kvs, const char * key ) {
	for( ParsedKeyValue kv : kvs ) {
		if( StrCaseEqual( kv.key, key ) ) {
			return kv.value;
		}
	}

	return Span< const char >( NULL, 0 );
}

static void SetKey( Span< ParsedKeyValue > kvs, const char * key, Span< const char > value ) {
	for( ParsedKeyValue & kv : kvs ) {
		if( StrCaseEqual( kv.key, key ) ) {
			kv.value = value;
		}
	}
}

static bool ParseArg( const char * arg, bool * compress, bool * write_obj ) {
	*compress = *compress || StrEqual( arg, "--compress" );
	*write_obj = *write_obj || StrEqual( arg, "--obj" );
	return StrEqual( arg, "--compress" ) || StrEqual( arg, "--obj" );
}

int main( int argc, char ** argv ) {
	bool compress = false;
	bool write_obj = false;
	const char * src_path = NULL;

	{
		bool ok = true;

		if( argc < 2 || argc > 4 ) {
			ok = false;
		}

		if( argc == 3 ) {
			ok = ok && ParseArg( argv[ 1 ], &compress, &write_obj );
		}

		if( argc == 4 ) {
			ok = ok && ParseArg( argv[ 2 ], &compress, &write_obj );
		}

		if( !ok ) {
			printf( "Usage: %s [--compress] [--obj] <file.map>\n", argv[ 0 ] );
			return 1;
		}

		src_path = argv[ argc - 1 ];
	}

	Span< char > src = ReadFileBinary( sys_allocator, src_path ).cast< char >();
	if( src.ptr == NULL ) {
		char * msg = ( *sys_allocator )( "Can't read {}", src_path );
		perror( msg );
		Free( sys_allocator, msg );
		return 1;
	}
	defer { Free( sys_allocator, src.ptr ); };

	// we strip comments from src so make a copy that we can save into MapSection_Source
	Span< char > immutable_src_copy = CloneSpan( sys_allocator, src );
	defer { Free( sys_allocator, immutable_src_copy.ptr ); };

	constexpr size_t arena_size = 1024 * 1024 * 1024; // 1GB
	ArenaAllocator arena( sys_allocator->allocate( arena_size, 16 ), arena_size );

	// parse the .map
	std::vector< ParsedEntity > entities = ParseEntities( src );

	// warn if there are any patches
	for( const ParsedEntity & entity : entities ) {
		if( entity.patches.size() > 0 ) {
			printf( "Dieselmap doesn't support patches btw\n" );
			break;
		}
	}

	// flatten func_groups into entity 0
	{
		TracyZoneScopedN( "Flatten func_groups" );

		for( ParsedEntity & entity : entities ) {
			if( GetKey( entity.kvs.span(), "classname" ) != "func_group" )
				continue;

			for( const ParsedBrush & brush : entity.brushes ) {
				entities[ 0 ].brushes.push_back( brush );
			}
			for( const ParsedPatch & patch : entity.patches ) {
				entities[ 0 ].patches.push_back( patch );
			}
		}
	}

	// fix up entity models
	{
		TracyZoneScopedN( "fix up entity models" );

		for( ParsedEntity & entity : entities ) {
			Span< const char > model = GetKey( entity.kvs.span(), "model" );
			if( FileExtension( model ) == ".glb" ) {
				SetKey( entity.kvs.span(), "model", StripExtension( model ) );
			}
		}
	}

	// generate geometries
	std::vector< CompiledEntity > compiled_entities;

	{
		TracyZoneScopedN( "Compile entities" );

		for( ParsedEntity & entity : entities ) {
			if( GetKey( entity.kvs.span(), "classname" ) == "func_group" )
				continue;

			CompiledEntity compiled = {
				.render_geometry = GenerateRenderGeometry( entity, !write_obj ),
				.collision_geometry = GenerateCollisionGeometry( entity ),
			};

			for( ParsedKeyValue kv : entity.kvs ) {
				compiled.key_values.push_back( kv );
			}

			compiled_entities.push_back( compiled );
		}
	}

	// flatten everything into linear arrays
	DynamicArray< MapEntity > flat_entities( &arena );
	DynamicArray< char > flat_entity_data( &arena );
	DynamicArray< MapEntityKeyValue > flat_entity_key_values( &arena );
	DynamicArray< MapModel > flat_models( &arena );
	DynamicArray< MapKDTreeNode > flat_nodes( &arena );
	DynamicArray< MapBrush > flat_brushes( &arena );
	DynamicArray< u32 > flat_brush_indices( &arena );
	DynamicArray< Plane > flat_brush_planes( &arena );
	DynamicArray< MapMesh > flat_meshes( &arena );
	DynamicArray< Vec3 > flat_vertex_positions( &arena );
	DynamicArray< MapVertex > flat_vertices( &arena );
	DynamicArray< u32 > flat_vertex_indices( &arena );

	{
		TracyZoneScopedN( "Flatten render/collision geometry" );

		for( CompiledEntity & entity : compiled_entities ) {
			u32 first_mesh = checked_cast< u32 >( flat_meshes.size() );

			for( const CompiledMesh & mesh : entity.render_geometry ) {
				MapMesh map_mesh;
				map_mesh.material = mesh.material;
				map_mesh.first_vertex_index = flat_vertex_indices.size();
				map_mesh.num_vertices = mesh.indices.size();
				flat_meshes.add( map_mesh );

				size_t base_vertex = flat_vertex_positions.size();
				for( const InterleavedMapVertex & v : mesh.vertices ) {
					flat_vertex_positions.add( v.position );
					flat_vertices.add( { v.normal, v.uv } );
				}
				for( u32 idx : mesh.indices ) {
					flat_vertex_indices.add( base_vertex + idx );
				}
			}

			size_t base_node = flat_nodes.size();
			size_t base_brush = flat_brushes.size();
			size_t base_brush_index = flat_brush_indices.size();
			size_t base_brush_plane = flat_brush_planes.size();

			for( MapKDTreeNode & node : entity.collision_geometry.nodes ) {
				if( MapKDTreeNode::is_leaf( node ) )
					node.leaf.first_brush += base_brush_index;
				else
					node.node.front_child += base_node;
			}
			for( MapBrush & brush : entity.collision_geometry.brushes ) {
				brush.first_plane += base_brush_plane;
			}
			for( u32 & brush_index : entity.collision_geometry.brush_indices ) {
				brush_index += base_brush;
			}

			flat_nodes.add_many( VectorToSpan( entity.collision_geometry.nodes ) );
			flat_brushes.add_many( VectorToSpan( entity.collision_geometry.brushes ) );
			flat_brush_planes.add_many( VectorToSpan( entity.collision_geometry.planes ) );
			flat_brush_indices.add_many( VectorToSpan( entity.collision_geometry.brush_indices ) );

			if( entity.render_geometry.size() > 0 || entity.collision_geometry.nodes.size() > 0 ) {
				MapModel model = {
					.bounds = entity.collision_geometry.bounds,
					.solidity = entity.collision_geometry.solidity,
					.root_node = checked_cast< u32 >( base_node ),
					.first_mesh = first_mesh,
					.num_meshes = checked_cast< u32 >( entity.render_geometry.size() ),
				};

				entity.key_values.push_back( ParsedKeyValue {
					.key = "model",
					.value = MakeSpan( arena( "*{}", flat_models.size() ) ),
				} );

				flat_models.add( model );
			}
		}
	}

	{
		TracyZoneScopedN( "Flatten key-values" );

		for( const CompiledEntity & entity : compiled_entities ) {
			MapEntity map_entity;
			map_entity.first_key_value = checked_cast< u32 >( flat_entity_key_values.size() );
			map_entity.num_key_values = checked_cast< u32 >( entity.key_values.size() );

			for( const ParsedKeyValue kv : entity.key_values ) {
				MapEntityKeyValue map_kv;
				map_kv.offset = flat_entity_data.size();
				map_kv.key_size = kv.key.n;
				map_kv.value_size = kv.value.n;
				flat_entity_key_values.add( map_kv );

				flat_entity_data.add_many( kv.key );
				flat_entity_data.add_many( kv.value );
			}

			flat_entities.add( map_entity );
		}
	}

	// write to disk
	MapData flattened;
	flattened.entities = flat_entities.span();
	flattened.entity_data = flat_entity_data.span();
	flattened.entity_kvs = flat_entity_key_values.span();
	flattened.models = flat_models.span();
	flattened.nodes = flat_nodes.span();
	flattened.brushes = flat_brushes.span();
	flattened.brush_indices = flat_brush_indices.span();
	flattened.brush_planes = flat_brush_planes.span();
	flattened.meshes = flat_meshes.span();
	flattened.vertex_positions = flat_vertex_positions.span();
	flattened.vertices = flat_vertices.span();
	flattened.vertex_indices = flat_vertex_indices.span();

	if( write_obj ) {
		const char * obj_path = arena( "{}.obj", StripExtension( src_path ) );
		WriteObj( &arena, obj_path, &flattened );
	}
	else {
		const char * cdmap_path = arena( "{}.cdmap", StripExtension( src_path ) );
		WriteCDMap( &arena, cdmap_path, immutable_src_copy, &flattened, compress );
	}

	// TODO: generate render geometry
	// - figure out what postprocessing we need e.g. welding
	// - extend void render geometry
	// - extend void brushes

	Free( sys_allocator, arena.get_memory() );

	return 0;
}
