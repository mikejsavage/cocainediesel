#include "qcommon/base.h"
#include "qcommon/platform/net.h"
#include "gameshared/q_shared.h"

#if PLATFORM_WINDOWS
#include "qcommon/platform/windows_net_headers.h"
#elif PLATFORM_UNIX
#include "qcommon/platform/unix_net_headers.h"
#endif

static IPAndPort SockaddrToCD( const sockaddr_storage * sockaddr ) {
	IPAndPort address = { };
	if( sockaddr->ss_family == AF_INET ) {
		const sockaddr_in * ipv4 = ( const sockaddr_in * ) sockaddr;
		address.ip.family = AddressFamily_IPv4;
		address.port = ntohs( ipv4->sin_port );
		memcpy( &address.ip.v4, &ipv4->sin_addr.s_addr, sizeof( address.ip.v4 ) );
	}
	else {
		const sockaddr_in6 * ipv6 = ( const sockaddr_in6 * ) sockaddr;
		address.ip.family = AddressFamily_IPv6;
		address.port = ntohs( ipv6->sin6_port );
		memcpy( &address.ip.v6, &ipv6->sin6_addr.s6_addr, sizeof( address.ip.v6 ) );
	}
	return address;
}

static sockaddr_storage CDToSockaddr( IPAndPort address, socklen_t * size ) {
	sockaddr_storage sockaddr = { };
	if( address.ip.family == AddressFamily_IPv4 ) {
		sockaddr_in & ipv4 = ( sockaddr_in & ) sockaddr;
		sockaddr.ss_family = AF_INET;
		ipv4.sin_port = htons( address.port );
		memcpy( &ipv4.sin_addr.s_addr, &address.ip.v4, sizeof( address.ip.v4 ) );
		if( size != NULL ) {
			*size = sizeof( ipv4 );
		}
	}
	else {
		sockaddr_in6 & ipv6 = ( sockaddr_in6 & ) sockaddr;
		sockaddr.ss_family = AF_INET6;
		ipv6.sin6_port = htons( address.port );
		memcpy( &ipv6.sin6_addr.s6_addr, &address.ip.v6, sizeof( address.ip.v6 ) );
		if( size != NULL ) {
			*size = sizeof( ipv6 );
		}
	}
	return sockaddr;
}

static bool operator==( const IPv4 & a, const IPv4 & b ) {
	return memcmp( &a, &b, sizeof( a ) ) == 0;
}

static bool operator==( const IPv6 & a, const IPv6 & b ) {
	return memcmp( &a, &b, sizeof( a ) ) == 0;
}

bool operator==( const IP & a, const IP & b ) {
	if( a.family != b.family )
		return false;
	return a.family == AddressFamily_IPv4 ? a.v4 == b.v4 : a.v6 == b.v6;
}

bool operator!=( const IP & a, const IP & b ) {
	return !( a == b );
}

bool operator==( const IPAndPort & a, const IPAndPort & b ) {
	return a.ip == b.ip && a.port == b.port;
}

bool operator!=( const IPAndPort & a, const IPAndPort & b ) {
	return !( a == b );
}

void format( FormatBuffer * fb, const IPAndPort & address, const FormatOpts & opts ) {
	sockaddr_storage sockaddr = CDToSockaddr( address, NULL );

	char ntop[ INET6_ADDRSTRLEN ];
	char buf[ 64 ];
	if( address.ip.family == AddressFamily_IPv4 ) {
		const in_addr * src = &( ( const sockaddr_in * ) &sockaddr )->sin_addr;
		inet_ntop( sockaddr.ss_family, src, ntop, sizeof( ntop ) );
		ggformat( buf, sizeof( buf ), "{}:{}", ntop, address.port );
	}
	else {
		const in6_addr * src = &( ( const sockaddr_in6 * ) &sockaddr )->sin6_addr;
		inet_ntop( sockaddr.ss_family, src, ntop, sizeof( ntop ) );
		ggformat( buf, sizeof( buf ), "[{}]:{}", ntop, address.port );
	}

	format( fb, buf, opts );
}

Span< const char > SplitIntoHostnameAndPort( Span< const char > str, u16 * port ) {
	*port = 0;

	bool is_portless_ipv6 = false;
	if( str[ 0 ] != '[' ) {
		const char * first_colon = StrChr( str, ':' );
		if( first_colon != NULL ) {
			Span< const char > after_first_colon = str + ( first_colon - str.ptr ) + 1;
			const char * second_colon = StrChr( after_first_colon, ':' );
			is_portless_ipv6 = second_colon != NULL;
		}
	}

	const char * last_colon = StrRChr( str, ':' );
	if( last_colon == NULL || is_portless_ipv6 ) {
		return str;
	}

	*port = Default( SpanToUnsigned< u16 >( str.slice( last_colon - str.ptr + 1, str.n ) ), u16( 0 ) );
	return str.slice( 0, last_colon - str.ptr );
}

Optional< IP > DNS( Span< const char > hostname, DNSFamily family ) {
	struct addrinfo hints = { };
	hints.ai_flags = AI_ADDRCONFIG;
	switch( family ) {
		case DNSFamily_Any: hints.ai_family = AF_UNSPEC; break;
		case DNSFamily_IPv4: hints.ai_family = AF_INET; break;
		case DNSFamily_IPv6: hints.ai_family = AF_INET6; break;
	}

	char c_hostname[ 1024 ];
	Assert( hostname.n < sizeof( c_hostname ) );
	ggformat( c_hostname, sizeof( c_hostname ), "{}", hostname );

	struct addrinfo * addresses;
	int err = getaddrinfo( c_hostname, "1", &hints, &addresses );
	if( err != 0 ) {
		return NONE;
	}

	sockaddr_storage storage = { };
	memcpy( &storage, addresses->ai_addr, addresses->ai_addrlen );
	freeaddrinfo( addresses );
	return SockaddrToCD( &storage ).ip;
}

static Optional< Opaque< Socket > > OpenSocket( AddressFamily family, UDPOrTCP type, u16 port, const char * device = NULL ) {
	Optional< Opaque< Socket > > socket = OpenOSSocket( family, type, port );
	if( !socket.exists ) {
		return NONE;
	}

	OSSocketMakeNonblocking( socket.value );

	if( type == UDPOrTCP_UDP ) {
		OSSocketSetSockOptOne( socket.value, SOL_SOCKET, SO_BROADCAST );
	}
	else {
		OSSocketSetSockOptOne( socket.value, IPPROTO_TCP, TCP_NODELAY );
	}

	if( family == AddressFamily_IPv6 ) {
		OSSocketSetSockOptOne( socket.value, IPPROTO_IPV6, IPV6_V6ONLY );
	}

	if( port != 0 ) {
		OSSocketSetSockOptOne( socket.value, SOL_SOCKET, SO_REUSEADDR );
	}

	sockaddr_in address4 = { };
	address4.sin_family = AF_INET;
	address4.sin_port = htons( port );
	address4.sin_addr.s_addr = htonl( INADDR_ANY );

	sockaddr_in6 address6 = {
		.sin6_family = AF_INET6,
		.sin6_port = htons( port ),
		.sin6_addr = in6addr_any,
	};

#if PLATFORM_LINUX
	if( device != NULL && !StrEqual( device, "" ) ) {
		if( !OSSocketBindToInterface( socket.value, device ) ) {
			Fatal( "sv_interface: %s isn't a valid interface name to bind to", device );
		}
	}
#endif

	const sockaddr * address = family == AddressFamily_IPv4 ? ( const sockaddr * ) &address4 : ( const sockaddr * ) &address6;
	int address_size = family == AddressFamily_IPv4 ? sizeof( address4 ) : sizeof( address6 );

	if( !BindOSSocket( socket.value, address, address_size ) ) {
		CloseOSSocket( socket.value );
		return NONE;
	}

	return socket.value;
}

UDPSocket NewUDPClient() {
	Optional< Opaque< Socket > > ipv4 = OpenSocket( AddressFamily_IPv4, UDPOrTCP_UDP, 0 );
	Optional< Opaque< Socket > > ipv6 = OpenSocket( AddressFamily_IPv6, UDPOrTCP_UDP, 0 );

	if( !ipv4.exists && !ipv6.exists ) {
		Fatal( "Can't open either of an IPv4 or IPv6 UDP client" );
	}

	return { ipv4, ipv6 };
}

UDPSocket NewUDPServer( const char * device, u16 port ) {
	Optional< Opaque< Socket > > ipv4 = OpenSocket( AddressFamily_IPv4, UDPOrTCP_UDP, port, device );
	Optional< Opaque< Socket > > ipv6 = OpenSocket( AddressFamily_IPv6, UDPOrTCP_UDP, port, device );

	if( !ipv4.exists && !ipv6.exists ) {
		Fatal( "Can't open either of an IPv4 or IPv6 UDP server" );
	}

	return { ipv4, ipv6 };
}

void ShutdownUDPSocket( UDPSocket socket ) {
	if( socket.ipv4.exists ) CloseOSSocket( socket.ipv4.value );
	if( socket.ipv6.exists ) CloseOSSocket( socket.ipv6.value );
}

size_t UDPSend( UDPSocket udp, IPAndPort destination, const void * data, size_t n ) {
	if( destination == kNullAddress ) {
		return 0;
	}

	Optional< Opaque< Socket > > socket = destination.ip.family == AddressFamily_IPv4 ? udp.ipv4 : udp.ipv6;
	if( !socket.exists ) {
		return 0;
	}

	socklen_t sockaddr_size;
	sockaddr_storage sockaddr = CDToSockaddr( destination, &sockaddr_size );

	return Default( OSSocketSend( socket.value, data, n, &sockaddr, sockaddr_size ), size_t( 0 ) );
}

size_t UDPReceive( UDPSocket socket, IPAndPort * source, void * data, size_t n ) {
	if( socket.ipv4.exists ) {
		sockaddr_storage sockaddr;
		Optional< size_t > received = OSSocketReceive( socket.ipv4.value, data, n, &sockaddr );
		if( Default( received, size_t( 0 ) ) > 0 ) {
			*source = SockaddrToCD( &sockaddr );
			return received.value;
		}
	}

	if( socket.ipv6.exists ) {
		sockaddr_storage sockaddr;
		Optional< size_t > received = OSSocketReceive( socket.ipv6.value, data, n, &sockaddr );
		if( Default( received, size_t( 0 ) ) > 0 ) {
			*source = SockaddrToCD( &sockaddr );
			return received.value;
		}
	}

	return 0;
}

TCPServer NewTCPServer( const char * device, u16 port ) {
	Optional< Opaque< Socket > > ipv4 = OpenSocket( AddressFamily_IPv4, UDPOrTCP_TCP, port, device );
	Optional< Opaque< Socket > > ipv6 = OpenSocket( AddressFamily_IPv6, UDPOrTCP_TCP, port, device );

	if( !ipv4.exists && !ipv6.exists ) {
		Fatal( "Can't open either of an IPv4 or IPv6 TCP server" );
	}

	if( ipv4.exists ) OSSocketListen( ipv4.value );
	if( ipv6.exists ) OSSocketListen( ipv6.value );

	return { ipv4, ipv6 };
}

void ShutdownTCPServer( TCPServer server ) {
	if( server.ipv4.exists ) CloseOSSocket( server.ipv4.value );
	if( server.ipv6.exists ) CloseOSSocket( server.ipv6.value );
}

static Optional< TCPServerClient > Accept( Optional< Opaque< Socket > > socket ) {
	if( !socket.exists )
		return NONE;

	sockaddr_storage sockaddr;
	Optional< Opaque< Socket > > accepted = OSSocketAccept( socket.value, &sockaddr );
	if( !accepted.exists )
		return NONE;

	OSSocketMakeNonblocking( accepted.value );
	return TCPServerClient { SockaddrToCD( &sockaddr ), accepted.value };
}

void ShutdownTCPServerClient( TCPServerClient client ) {
	CloseOSSocket( client.socket );
}

Optional< TCPServerClient > TCPAccept( TCPServer server ) {
	Optional< TCPServerClient > ipv4 = Accept( server.ipv4 );
	return ipv4.exists ? ipv4 : Accept( server.ipv6 );
}

Optional< size_t > TCPSend( TCPServerClient client, const void * data, size_t n ) {
	return OSSocketSend( client.socket, data, n, NULL, 0 );
}

Optional< size_t > TCPReceive( TCPServerClient client, void * data, size_t n ) {
	return OSSocketReceive( client.socket, data, n, NULL );
}
