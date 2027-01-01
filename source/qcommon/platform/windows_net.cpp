#include "qcommon/platform.h"

#if PLATFORM_WINDOWS

#include "qcommon/platform/windows_mini_windows_h.h"
#include <io.h>

#include "qcommon/platform/windows_net_headers.h"

#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/platform/net.h"

struct Socket {
	SOCKET socket;
};

[[noreturn]] static void FatalWSA( const char * name ) {
	int err = WSAGetLastError();

	char buf[ 1024 ];
	FormatMessageA( FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL,
		err, MAKELANGID( LANG_NEUTRAL, SUBLANG_DEFAULT ), buf, sizeof( buf ), NULL );

	while( strlen( buf ) > 0 ) {
		char last = buf[ strlen( buf ) - 1 ];
		if( last != '\r' && last != '\n' )
			break;
		buf[ strlen( buf ) - 1 ] = '\0';
	}

	Fatal( "%s: %s (%d)", name, buf, err );
}

void InitNetworking() {
	TracyZoneScoped;

	WSADATA wsa_data;
	if( WSAStartup( MAKEWORD( 2, 2 ), &wsa_data ) != 0 ) {
		FatalWSA( "WSAStartup" );
	}
}

void ShutdownNetworking() {
	if( WSACleanup() != 0 ) {
		FatalWSA( "WSACleanup" );
	}
}

Optional< Opaque< Socket > > OpenOSSocket( AddressFamily family, UDPOrTCP type, u16 port ) {
	int first_arg = family == AddressFamily_IPv4 ? AF_INET : AF_INET6;
	int second_arg = type == UDPOrTCP_UDP ? SOCK_DGRAM : SOCK_STREAM;
	int third_arg = type == UDPOrTCP_UDP ? IPPROTO_UDP : IPPROTO_TCP;

	SOCKET s = socket( first_arg, second_arg, third_arg );
	if( s == INVALID_SOCKET ) {
		FatalWSA( "socket" );
	}

	return Opaque( Socket { s } );
}

bool BindOSSocket( Opaque< Socket > socket, const sockaddr * address, int address_size ) {
	if( bind( socket.unwrap()->socket, address, address_size ) == SOCKET_ERROR ) {
		if( WSAGetLastError() == WSAEADDRNOTAVAIL ) {
			return false;
		}
		FatalWSA( "bind" );
	}

	return true;
}

void CloseOSSocket( Opaque< Socket > socket ) {
	if( closesocket( socket.unwrap()->socket ) == SOCKET_ERROR ) {
		FatalWSA( "closesocket" );
	}
}

void OSSocketMakeNonblocking( Opaque< Socket > socket ) {
	u_long one = 1;
	if( ioctlsocket( socket.unwrap()->socket, FIONBIO, &one ) == SOCKET_ERROR ) {
		FatalWSA( "ioctlsocket" );
	}
}

void OSSocketSetSockOptOne( Opaque< Socket > socket, int level, int opt ) {
	int one = 1;
	if( setsockopt( socket.unwrap()->socket, level, opt, ( char * ) &one, sizeof( one ) ) == SOCKET_ERROR ) {
		FatalWSA( "setsockopt" );
	}
}

Optional< size_t > OSSocketSend( Opaque< Socket > socket, const void * data, size_t n, const sockaddr_storage * destination, size_t destination_size ) {
	int ret = sendto( socket.unwrap()->socket, ( const char * ) data, checked_cast< int >( n ), 0,
		( const sockaddr * ) destination, checked_cast< int >( destination_size ) );
	if( ret == SOCKET_ERROR ) {
		int error = WSAGetLastError();
		if( error == WSAEWOULDBLOCK ) {
			return 0;
		}
		if( error == WSAENETUNREACH || error == WSAENETRESET || error == WSAECONNABORTED || error == WSAECONNRESET || error == WSAEHOSTUNREACH ) {
			return NONE;
		}
		FatalWSA( "sendto" );
	}

	return checked_cast< size_t >( ret );
}

Optional< size_t > OSSocketReceive( Opaque< Socket > socket, void * data, size_t n, sockaddr_storage * source ) {
	int source_size = sizeof( sockaddr_in6 );
	int ret = recvfrom( socket.unwrap()->socket, ( char * ) data, n, 0, ( sockaddr * ) source, &source_size );
	if( ret == SOCKET_ERROR ) {
		int error = WSAGetLastError();
		if( error == WSAEWOULDBLOCK ) {
			return 0;
		}
		if( error == WSAECONNABORTED || error == WSAECONNRESET ) {
			return NONE;
		}
		FatalWSA( "recvfrom" );
	}

	return checked_cast< size_t >( ret );
}

void OSSocketListen( Opaque< Socket > socket ) {
	if( listen( socket.unwrap()->socket, 8 ) == SOCKET_ERROR ) {
		FatalWSA( "listen" );
	}
}

Optional< Opaque< Socket > > OSSocketAccept( Opaque< Socket > socket, sockaddr_storage * address ) {
	int address_size = sizeof( sockaddr_in6 );
	SOCKET client = accept( socket.unwrap()->socket, ( sockaddr * ) address, &address_size );
	if( client == INVALID_SOCKET ) {
		int error = WSAGetLastError();
		if( error == WSAEWOULDBLOCK ) {
			return NONE;
		}
		FatalWSA( "accept" );
	}

	return Opaque( Socket { client } );
}

void WaitForUDPServer( UDPSocket server, u32 timeout_ms ) {
	BoundedDynamicArray< WSAPOLLFD, 2 > fds = { };
	if( server.ipv4.exists ) {
		fds.must_add( { server.ipv4->unwrap()->socket, POLLRDNORM } );
	}
	if( server.ipv6.exists ) {
		fds.must_add( { server.ipv6->unwrap()->socket, POLLRDNORM } );
	}

	while( true ) {
		int ret = WSAPoll( fds.ptr(), fds.size(), timeout_ms );
		if( ret >= 0 )
			break;
		FatalErrno( "poll" );
	}
}

void WaitForTCPServer(
	TempAllocator * temp, Optional< u32 > timeout_ms, TCPServer server, bool * server_ready,
	const TCPServerClient * clients, const bool * wait_for_read, size_t num_clients, bool * client_ready
) {
}
// // TODO: use the proper windows api instead of select
// void WaitForSockets( TempAllocator * temp, const Socket * sockets, size_t num_sockets, s64 timeout_ms, WaitForSocketWriteableBool wait_for_writeable, WaitForSocketResult * results ) {
// 	fd_set read_fds, write_fds;
// 	FD_ZERO( &read_fds );
// 	FD_ZERO( &write_fds );
// 	for( size_t i = 0; i < num_sockets; i++ ) {
// 		if( sockets[ i ].ipv4 != 0 ) {
// 			FD_SET( HandleToOSSocket( sockets[ i ].ipv4 ), &read_fds );
// 			FD_SET( HandleToOSSocket( sockets[ i ].ipv4 ), &write_fds );
// 		}
// 		if( sockets[ i ].ipv6 != 0 ) {
// 			FD_SET( HandleToOSSocket( sockets[ i ].ipv6 ), &read_fds );
// 			FD_SET( HandleToOSSocket( sockets[ i ].ipv6 ), &write_fds );
// 		}
// 	}
//
// 	timeval timeout;
// 	timeout.tv_sec = timeout_ms / 1000;
// 	timeout.tv_usec = ( timeout_ms % 1000 ) * 1000;
//
// 	fd_set * write_fds_ptr = wait_for_writeable ? &write_fds : NULL;
// 	int ret = select( 0, &read_fds, write_fds_ptr, NULL, &timeout );
// 	if( ret == SOCKET_ERROR ) {
// 		FatalWSA( "select" );
// 	}
//
// 	if( results == NULL )
// 		return;
//
// 	for( size_t i = 0; i < num_sockets; i++ ) {
// 		results[ i ] = { };
//
// 		if( sockets[ i ].ipv4 != 0 ) {
// 			if( FD_ISSET( HandleToOSSocket( sockets[ i ].ipv4 ), &read_fds ) ) {
// 				results[ i ].readable = true;
// 			}
// 			if( FD_ISSET( HandleToOSSocket( sockets[ i ].ipv4 ), &write_fds ) ) {
// 				results[ i ].writeable = true;
// 			}
// 		}
//
// 		if( sockets[ i ].ipv6 != 0 ) {
// 			if( FD_ISSET( HandleToOSSocket( sockets[ i ].ipv6 ), &read_fds ) ) {
// 				results[ i ].readable = true;
// 			}
// 			if( FD_ISSET( HandleToOSSocket( sockets[ i ].ipv6 ), &write_fds ) ) {
// 				results[ i ].writeable = true;
// 			}
// 		}
// 	}
// }

#endif // #if PLATFORM_WINDOWS
