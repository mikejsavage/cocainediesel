#include "include/common.hlsl"
#include "include/fog.hlsl"
#include "include/skinning.hlsl"

#include "include/standard_renderpass.hlsl"

struct DrawCallPushConstants {
	vk::BufferPointer< Float3x4 > model_transform;
	vk::BufferPointer< OutlineUniforms > outline;
	vk::BufferPointer< Float3x4 > pose;
};
[[vk::push_constant]] DrawCallPushConstants u_DrawCall;


struct VertexInput {
	[[vk::location( VertexAttribute_Position )]] float3 position : POSITION;
	[[vk::location( VertexAttribute_Normal )]] float3 normal : NORMAL;
#ifdef SKINNED
	[[vk::location( VertexAttribute_JointIndices )]] uint4 indices : BLENDINDICES;
	[[vk::location( VertexAttribute_JointWeights )]] float4 weights : BLENDWEIGHT;
#endif
};

struct VertexOutput {
	float3 world_position : POSITION;
	float4 position : SV_Position;
};

VertexOutput VertexMain( VertexInput input ) {
	float3x4 M = u_DrawCall.model_transform.Get().m;

#ifdef SKINNED
	M = mul34( M, SkinningMatrix( u_DrawCall.pose, input.indices, input.weights ) );
#endif

	float3 position = mul34( M, float4( input.position, 1.0f ) ).xyz;
	float3 normal = sign( determinant( ( float3x3 ) M ) ) * mul( Adjugate( M ), input.normal );

	VertexOutput output;
	output.world_position = position + normal * u_DrawCall.outline.Get().height;
	output.position = mul( u_View[ 0 ].P, mul34( u_View[ 0 ].V, float4( output.world_position, 1.0f ) ) );
	return output;
}

float4 FragmentMain( VertexOutput v ) : FragmentShaderOutput_Albedo {
	return float4( VoidFog( u_DrawCall.outline.Get().color.rgb, v.world_position.z ), VoidFogAlpha( u_DrawCall.outline.Get().color.a, v.world_position.z ) );
}
