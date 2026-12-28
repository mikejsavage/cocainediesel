#pragma once

#include "qcommon/types.h"
#include "qcommon/opaque.h"

/*
 * new design:
 * struct IP;
 * struct IPAndPort;
 *
 * struct UDPSocket {
 *     Optional< Opaque< Socket > > ipv4, ipv6;
 * };
 *
 * struct TCPServer {
 * Optional< Opaque< Socket > > ipv4, ipv6;
 * };
 * struct TCPServerClient {
 * Opaque< Socket > socket;
 * };
 */

enum AddressFamily {
	AddressFamily_IPv4,
	AddressFamily_IPv6,
};

struct IPv4 { u8 ip[ 4 ]; };
struct IPv6 { u8 ip[ 16 ]; };

struct IP {
	AddressFamily family;
	union {
		IPv4 v4;
		IPv6 v6;
	};
};

struct IPAndPort {
	IP ip;
	u16 port;
};

constexpr IPAndPort kNullAddress = { };

constexpr IP kBroadcastAddress = {
	.family = AddressFamily_IPv4,
	.v4 = { { 255, 255, 255, 255 } },
};

constexpr IP kLoopbackAddress = {
	.family = AddressFamily_IPv4,
	.v4 = { { 127, 0, 0, 1 } },
};

bool operator==( const IP & a, const IP & b );
bool operator!=( const IP & a, const IP & b );
bool operator==( const IPAndPort & a, const IPAndPort & b );
bool operator!=( const IPAndPort & a, const IPAndPort & b );

void format( FormatBuffer * fb, const IPAndPort & address, const FormatOpts & opts );

struct Socket;
template<> inline constexpr size_t OpaqueSize< Socket > = 4;
template<> inline constexpr bool OpaqueCopyable< Socket > = true;

struct UDPSocket {
	Optional< Opaque< Socket > > ipv4, ipv6;
};

struct TCPServer {
	Optional< Opaque< Socket > > ipv4, ipv6;
};

struct TCPServerClient {
	IPAndPort address;
	Opaque< Socket > socket;
};

void InitNetworking();
void ShutdownNetworking();

enum DNSFamily {
	DNSFamily_Any,
	DNSFamily_IPv4,
	DNSFamily_IPv6,
};

Span< const char > SplitIntoHostnameAndPort( Span< const char > str, u16 * port );
Optional< IP > DNS( Span< const char > hostname, DNSFamily family );

UDPSocket NewUDPClient();
UDPSocket NewUDPServer( const char * interface, u16 port );
void ShutdownUDPSocket( UDPSocket socket );
size_t UDPSend( UDPSocket socket, IPAndPort destination, const void * data, size_t n );
size_t UDPReceive( UDPSocket socket, IPAndPort * source, void * data, size_t n );

TCPServer NewTCPServer( const char * interface, u16 port );
void ShutdownTCPServer( TCPServer server );
Optional< TCPServerClient > TCPAccept( TCPServer server );
void ShutdownTCPServerClient( TCPServerClient client );
bool TCPSend( TCPServerClient client, const void * data, size_t n, size_t * sent );
bool TCPSendFile( TCPServerClient client, FILE * file, size_t offset, size_t n, size_t * sent );
bool TCPReceive( TCPServerClient client, void * data, size_t n, size_t * received );

void WaitForUDPServer( UDPSocket server, u32 timeout_ms );
void WaitForTCPServer( TempAllocator * temp, Optional< u32 > timeout_ms, TCPServer server, bool * server_ready,
	const TCPServerClient * clients, const bool * wait_for_read, size_t num_clients, bool * client_ready );
