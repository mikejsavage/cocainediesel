#include "qcommon/platform.h"

#if PLATFORM_UNIX

#include <errno.h>
#include <poll.h>
#include <sys/ioctl.h>

#include "qcommon/platform/unix_net_headers.h"

#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/platform/net.h"

void InitNetworking() { }
void ShutdownNetworking() { }

struct Socket {
	int socket;
};

Optional< Opaque< Socket > > OpenOSSocket( AddressFamily family, UDPOrTCP type, u16 port ) {
	int s = socket(
		family == AddressFamily_IPv4 ? AF_INET : AF_INET6,
		type == UDPOrTCP_UDP ? SOCK_DGRAM : SOCK_STREAM,
		type == UDPOrTCP_UDP ? IPPROTO_UDP : IPPROTO_TCP
	);
	if( s == -1 ) {
		return NONE;
	}

#if PLATFORM_MACOS
	OSSocketSetSockOptOne( Socket{ s }, SOL_SOCKET, SO_NOSIGPIPE );
#endif

	return Opaque( Socket { s } );
}

bool BindOSSocket( Opaque< Socket > socket, const sockaddr * address, int address_size ) {
	if( bind( socket.unwrap()->socket, address, address_size ) == -1 ) {
		if( errno == EADDRNOTAVAIL ) {
			return false;
		}
		FatalErrno( "bind" );
	}

	return true;
}

void CloseOSSocket( Opaque< Socket > socket ) {
	if( close( socket.unwrap()->socket ) == -1 ) {
		FatalErrno( "CloseOSSocket" );
	}
}

void OSSocketMakeNonblocking( Opaque< Socket > socket ) {
	int one = 1;
	if( ioctl( socket.unwrap()->socket, FIONBIO, &one ) == -1 ) {
		FatalErrno( "ioctl" );
	}
}

void OSSocketSetSockOptOne( Opaque< Socket > socket, int level, int opt ) {
	int one = 1;
	if( setsockopt( socket.unwrap()->socket, level, opt, ( char * ) &one, sizeof( one ) ) == -1 ) {
		FatalErrno( "setsockopt" );
	}
}

#if PLATFORM_LINUX
bool OSSocketBindToInterface( Opaque< Socket > socket, const char * interface ) {
	if( setsockopt( socket.unwrap()->socket, SOL_SOCKET, SO_BINDTODEVICE, interface, strlen( interface ) ) == 0 )
		return true;
	if( errno == ENODEV )
		return false;
	FatalErrno( "setsockopt SO_BINDTODEVICE" );
}
#endif

bool OSSocketSend( Opaque< Socket > socket, const void * data, size_t n, const sockaddr_storage * destination, size_t destination_size, size_t * sent ) {
#if PLATFORM_MACOS
	constexpr int sendto_flags = 0;
#else
	constexpr int sendto_flags = MSG_NOSIGNAL;
#endif

	while( true ) {
		int ret = sendto( socket.unwrap()->socket, ( const char * ) data, checked_cast< int >( n ), sendto_flags,
			( const sockaddr * ) destination, checked_cast< int >( destination_size ) );
		if( ret == -1 ) {
			if( errno == EINTR ) {
				continue;
			}
			if( errno == EAGAIN || errno == EWOULDBLOCK ) {
				*sent = 0;
				return true;
			}

			return false;
		}

		*sent = checked_cast< size_t >( ret );
		return true;
	}
}

bool OSSocketReceive( Opaque< Socket > socket, void * data, size_t n, sockaddr_storage * source, size_t * received ) {
	socklen_t source_size = sizeof( sockaddr_in6 );

	while( true ) {
		int ret = recvfrom( socket.unwrap()->socket, ( char * ) data, n, 0, ( sockaddr * ) source, &source_size );
		if( ret == -1 ) {
			if( errno == EINTR ) {
				continue;
			}
			if( errno == EAGAIN ) {
				*received = 0;
				return true;
			}
			return false;
		}

		*received = checked_cast< size_t >( ret );
		return true;
	}
}

void OSSocketListen( Opaque< Socket > socket ) {
	if( listen( socket.unwrap()->socket, 8 ) == -1 ) {
		FatalErrno( "listen" );
	}
}

Optional< Opaque< Socket > > OSSocketAccept( Opaque< Socket > socket, sockaddr_storage * address ) {
	socklen_t address_size = sizeof( sockaddr_in6 );
	int client = accept( socket.unwrap()->socket, ( sockaddr * ) address, &address_size );
	return client == -1 ? NONE : Optional( Opaque( Socket { client } ) );
}

void WaitForUDPServer( UDPSocket server, u32 timeout_ms ) {
	BoundedDynamicArray< struct pollfd, 2 > fds = { };
	if( server.ipv4.exists ) {
		fds.must_add( { server.ipv4->unwrap()->socket, POLLIN } );
	}
	if( server.ipv6.exists ) {
		fds.must_add( { server.ipv6->unwrap()->socket, POLLIN } );
	}

	while( true ) {
		int ret = poll( fds.ptr(), fds.size(), timeout_ms );
		if( ret >= 0 )
			break;

		if( errno == EINTR ) {
			continue;
		}

		FatalErrno( "poll" );
	}
}

void WaitForTCPServer(
	TempAllocator * temp, Optional< u32 > timeout_ms, TCPServer server, bool * server_ready,
	const TCPServerClient * clients, const bool * wait_for_read, size_t num_clients, bool * client_ready
) {
	DynamicArray< struct pollfd > fds( temp );

	if( server.ipv4.exists ) {
		fds.add( pollfd { .fd = server.ipv4->unwrap()->socket, .events = POLLIN } );
	}
	if( server.ipv6.exists ) {
		fds.add( pollfd { .fd = server.ipv6->unwrap()->socket, .events = POLLIN } );
	}

	size_t first_client_idx = fds.size();
	for( size_t i = 0; i < num_clients; i++ ) {
		fds.add( pollfd {
			.fd = clients[ i ].socket.unwrap()->socket,
			.events = short( wait_for_read[ i ] ? POLLIN : POLLOUT ),
		} );
	}

	printf( "poll time\n" );
	while( true ) {
		int ret = poll( fds.ptr(), fds.size(), timeout_ms.exists ? timeout_ms.value : -1 );
		if( ret >= 0 )
			break;

		if( errno == EINTR ) {
			continue;
		}

		FatalErrno( "poll" );
	}
	printf( "poll over\n" );

	*server_ready = false;
	for( size_t i = 0; i < first_client_idx; i++ ) {
		if( fds[ i ].revents & POLLIN ) {
			*server_ready = true;
		}
	}

	for( size_t i = first_client_idx; i < fds.size(); i++ ) {
		client_ready[ i - first_client_idx ] = fds[ i ].revents != 0;
	}
}

#endif // #if PLATFORM_UNIX
