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

void ParseServerInfo( msg_t * msg, const NetAddress & address ) {
	Time request_time = { MSG_ReadUint64( msg ) };
	const char * name = MSG_ReadString( msg );
	const char * map = MSG_ReadString( msg );
	u8 num_players = MSG_ReadUint8( msg );
	u8 max_players = MSG_ReadUint8( msg );

	if( msg->readcount != msg->cursize || strlen( name ) >= sizeof( &ServerBrowserEntry::name ) || strlen( map ) >= sizeof( &ServerBrowserEntry::map ) ) {
		return;
	}

	Time ping = Min2( cls.monotonicTime - request_time, Milliseconds( 9999 ) );

	ServerBrowserEntry server = {
		.address = address,
		.ping = u16( ping.flicks / ( GGTIME_FLICKS_PER_SECOND / 1000 ) ),
		.num_players = num_players,
		.max_players = max_players,
	};

	SafeStrCpy( server.name, name, sizeof( server.name ) );
	SafeStrCpy( server.map, map, sizeof( server.map ) );

	servers.add( server );
}
