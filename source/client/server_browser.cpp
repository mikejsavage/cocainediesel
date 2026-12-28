#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/locked.h"
#include "qcommon/threads.h"
#include "qcommon/time.h"
#include "qcommon/version.h"
#include "client/client.h"
#include "client/server_browser.h"

#include "nanosort/nanosort.hpp"

#include <inttypes.h>

struct MasterServer {
	IPAndPort address;
	Opaque< Thread > resolver_thread;
	bool query_next_frame;
};

struct MasterServers {
	MasterServer servers[ ARRAY_COUNT( MASTER_SERVERS ) ];
	size_t num_dns_queries_in_flight;
};

static Locked< MasterServers > locked_master_servers;
static NonRAIIDynamicArray< ServerBrowserEntry > servers;

void InitServerBrowser() {
	TracyZoneScoped;

	locked_master_servers.data = { };
	InitMutex( &locked_master_servers.mutex );

	servers.init( sys_allocator );
}

void ShutdownServerBrowser() {
	servers.shutdown();

	// leak the mutex and resolver threads because we can't shut them down
	// quickly and reliably
}

Span< const ServerBrowserEntry > GetServerBrowserEntries() {
	return servers.span();
}

static void GetMasterServerAddress( void * data ) {
	TracyCSetThreadName( "Master server resolver" );

	size_t idx = size_t( uintptr_t( data ) );

	Optional< IP > ip = DNS( MASTER_SERVERS[ idx ], DNSFamily_Any );
	if( !ip.exists ) {
		Com_GGPrint( "Failed to resolve master server address: {}", MASTER_SERVERS[ idx ] );
		return;
	}

	DoUnderLock( &locked_master_servers, [ idx, ip ]( MasterServers * master_servers ) {
		master_servers->servers[ idx ].address = { ip.value, PORT_MASTER };
		master_servers->servers[ idx ].query_next_frame = true;
		master_servers->num_dns_queries_in_flight--;
	} );
}

static void QueryMasterServer( MasterServer * master ) {
	const char * command = master->address.ip.family == AddressFamily_IPv4 ? "getservers" : "getserversExt";

	TempAllocator temp = cls.frame_arena.temp();
	const char * query = temp( "{} {} {} full empty", command, APPLICATION_NOSPACES, s32( APP_PROTOCOL_VERSION ) );
	Netchan_OutOfBandPrint( cls.socket, master->address, "%s", query );
	master->query_next_frame = false;
}

void ServerBrowserFrame() {
	DoUnderLock( &locked_master_servers, []( MasterServers * master_servers ) {
		for( MasterServer & master : master_servers->servers ) {
			if( master.query_next_frame ) {
				JoinThread( master.resolver_thread );
				QueryMasterServer( &master );
			}
		}
	} );
}

void RefreshServerBrowser() {
	servers.clear();

	// query LAN servers
	{
		TempAllocator temp = cls.frame_arena.temp();
		const char * query = temp( "info {}", cls.monotonicTime.flicks );

		IPAndPort broadcast = { kBroadcastAddress, PORT_SERVER };
		Netchan_OutOfBandPrint( cls.socket, broadcast, "%s", query );
	}

	// query master servers
	DoUnderLock( &locked_master_servers, []( MasterServers * master_servers ) {
		for( MasterServer & master : master_servers->servers ) {
			QueryMasterServer( &master );
		}

		if( master_servers->num_dns_queries_in_flight == 0 ) {
			for( size_t i = 0; i < ARRAY_COUNT( MASTER_SERVERS ); i++ ) {
				if( master_servers->servers[ i ].address == kNullAddress ) {
					master_servers->servers[ i ].resolver_thread = NewThread( GetMasterServerAddress, ( void * ) uintptr_t( i ) );
				}
			}
		}
	} );
}

static u16 Bswap( u16 x ) {
	return ( x >> 8 ) | ( x << 8 );
}

void ParseMasterServerResponse( msg_t * msg, bool allow_ipv6 ) {
	TempAllocator temp = cls.frame_arena.temp();

	MSG_BeginReading( msg );
	MSG_ReadInt32( msg ); // skip the -1
	MSG_SkipData( msg, strlen( allow_ipv6 ? "getserversExtResponse" : "getServersResponse" ) );

	DynamicArray< IPAndPort > game_servers_to_query( &temp );

	bool ok = false;

	while( true ) {
		char separator = MSG_ReadInt8( msg );
		IP ip = { };

		if( separator == '\\' ) {
			ip.family = AddressFamily_IPv4;
			MSG_ReadData( msg, &ip.v4, sizeof( ip.v4 ) );
		}
		else if( separator == '/' ) {
			if( !allow_ipv6 ) {
				Com_Printf( "Master server responded with an IPv6 address when we only asked for IPv4\n" );
				break;
			}

			ip.family = AddressFamily_IPv6;
			MSG_ReadData( msg, &ip.v6, sizeof( ip.v6 ) );
		}
		else {
			Com_Printf( "Bad separator in master server response\n" );
			break;
		}

		u16 port = Bswap( MSG_ReadUint16( msg ) );
		if( port == 0 && msg->readcount == msg->cursize ) {
			ok = true;
			break;
		}

		if( msg->readcount > msg->cursize ) {
			Com_Printf( "Truncated master server response\n" );
			break;
		}

		game_servers_to_query.add( { ip, port } );
	}

	if( !ok ) {
		return;
	}

	nanosort( game_servers_to_query.begin(), game_servers_to_query.end(), []( const IPAndPort & a, const IPAndPort & b ) {
		if( a.ip.family != b.ip.family )
			return a.ip.family < b.ip.family;
		if( a.port != b.port )
			return a.port < b.port;
		int cmp = a.ip.family == AddressFamily_IPv4 ? memcmp( a.ip.v4.ip, b.ip.v4.ip, sizeof( a.ip.v4.ip ) ) : memcmp( a.ip.v6.ip, b.ip.v6.ip, sizeof( a.ip.v6.ip ) );
		return cmp < 0;
	} );

	const char * query = temp( "info {}", cls.monotonicTime.flicks );
	for( size_t i = 0; i < game_servers_to_query.size(); i++ ) {
		if( i > 0 && game_servers_to_query[ i ] == game_servers_to_query[ i - 1 ] )
			continue;
		Netchan_OutOfBandPrint( cls.socket, game_servers_to_query[ i ], "%s", query );
	}
}

void ParseGameServerResponse( msg_t * msg, const IPAndPort & address ) {
	// parse the response
	Time timestamp;
	char name[ 128 ];
	char map[ 32 ];
	int num_players;
	int max_players;
	u64 server_id;

	const char * info = MSG_ReadString( msg );
	int parsed = sscanf( info, "%" SCNu64 "\\\\n\\\\%127[^\\]\\\\m\\\\%31[^\\]\\\\u\\\\%d/%d\\\\id\\\\%" SCNu64 "\\\\EOT",
		&timestamp.flicks, name, map, &num_players, &max_players, &server_id );
	if( parsed != 6 ) {
		return;
	}

	// dedupe by address and also dedupe ipv4/ipv6 by serverid
	for( const ServerBrowserEntry & other : servers ) {
		if( other.id == server_id || other.address == address ) {
			return;
		}
	}

	ServerBrowserEntry server = { };
	server.address = address;
	server.id = server_id;
	SafeStrCpy( server.name, name, sizeof( server.name ) );
	SafeStrCpy( server.map, map, sizeof( server.map ) );
	server.ping = ToSeconds( Min2( cls.monotonicTime - timestamp, Milliseconds( 9999 ) ) ) * 1000.0f;
	server.num_players = num_players;
	server.max_players = max_players;

	servers.add( server );
}
