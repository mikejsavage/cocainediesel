#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/curl.h"
#include "qcommon/time.h"
#include "qcommon/version.h"
#include "client/client.h"
#include "client/server_browser.h"

#include <inttypes.h>

static NonRAIIDynamicArray< ServerBrowserEntry > servers;
static CurlRequest master_server_request;

void InitServerBrowser() {
	TracyZoneScoped;

	servers.init( sys_allocator );
}

void ShutdownServerBrowser() {
	servers.shutdown();
}

Span< const ServerBrowserEntry > GetServerBrowserEntries() {
	return servers.span();
}

struct MasterServerEntry {
	IPv4 ipv4;
	u16 ipv4_port;
	IPv6 ipv6;
	u16 ipv6_port;
};

static bool NonZero( IPv4 ipv4 ) {
	constexpr IPv4 zero = { };
	return memcmp( &ipv4, &zero, sizeof( ipv4 ) ) != 0;
}

static bool NonZero( IPv6 ipv6 ) {
	constexpr IPv6 zero = { };
	return memcmp( &ipv6, &zero, sizeof( ipv6 ) ) != 0;
}

static void HandleMasterServerResponse( int http_status, Span< const u8 > response ) {
	if( http_status != 200 ) {
		return;
	}

	if( response.n % sizeof( MasterServerEntry ) ) {
		return;
	}

	Span< const MasterServerEntry > entries = response.cast< const MasterServerEntry >();

	TempAllocator temp = cls.frame_arena.temp();
	const char * query = temp( "info {}", cls.monotonicTime.flicks );
	for( const MasterServerEntry & entry : entries ) {
		Optional< NetAddress > address = NONE;
		if( cls.socket.ipv4 != 0 && NonZero( entry.ipv4 ) ) {
			address = NetAddress {
				.family = AddressFamily_IPv4,
				.ipv4 = entry.ipv4,
				.port = entry.ipv4_port,
			};
		}
		if( !address.exists && cls.socket.ipv6 != 0 && NonZero( entry.ipv6 ) ) {
			address = NetAddress {
				.family = AddressFamily_IPv6,
				.ipv6 = entry.ipv6,
				.port = entry.ipv6_port,
			};
		}

		if( address.exists ) {
			Netchan_OutOfBandPrint( cls.socket, address.value, "%s", query );
		}
	}
}

void RefreshServerBrowser() {
	TempAllocator temp = cls.frame_arena.temp();

	servers.clear();

	// query LAN servers
	{
		const char * query = temp( "info {}", cls.monotonicTime.flicks );
		NetAddress broadcast = GetBroadcastAddress( PORT_SERVER );
		Netchan_OutOfBandPrint( cls.socket, broadcast, "%s", query );
	}

	// query master servers
	const char * url = temp( "{}/bin?game={x}&version={x}", kMasterServerUrl, 1, APP_PROTOCOL_VERSION );
	CancelDownload( &master_server_request ); // TODO: check it's in flight already
	StartDownload( &master_server_request, url, HandleMasterServerResponse );
}

void ParseGameServerResponse( msg_t * msg, const NetAddress & address ) {
	// parse the response
	Time timestamp;
	char name[ 128 ];
	char map[ 32 ];
	int num_players;
	int max_players;

	const char * info = MSG_ReadString( msg );
	int parsed = sscanf( info, "%" SCNu64 "\\\\n\\\\%127[^\\]\\\\m\\\\%31[^\\]\\\\u\\\\%d/%d\\\\EOT",
		&timestamp.flicks, name, map, &num_players, &max_players );
	if( parsed != 6 ) {
		return;
	}

	ServerBrowserEntry server = { };
	server.address = address;
	SafeStrCpy( server.name, name, sizeof( server.name ) );
	SafeStrCpy( server.map, map, sizeof( server.map ) );
	server.ping = ToSeconds( Min2( cls.monotonicTime - timestamp, Milliseconds( 9999 ) ) ) * 1000.0f;
	server.num_players = num_players;
	server.max_players = max_players;

	servers.add( server );
}
