#pragma once

#include "qcommon/types.h"
#include "qcommon/net.h"

enum UDPOrTCP {
	UDPOrTCP_UDP,
	UDPOrTCP_TCP,
};

struct sockaddr;
struct sockaddr_storage;

void InitNetworking();
void ShutdownNetworking();

Optional< Opaque< Socket > > OpenOSSocket( AddressFamily family, UDPOrTCP type, u16 port );
bool BindOSSocket( Opaque< Socket > socket, const sockaddr * address, int address_size );
void CloseOSSocket( Opaque< Socket > socket );

void OSSocketMakeNonblocking( Opaque< Socket > socket );
void OSSocketSetSockOptOne( Opaque< Socket > socket, int level, int opt );
bool OSSocketBindToInterface( Opaque< Socket > socket, const char * interface );

// these return false if the tcp connection was closed
bool OSSocketSend( Opaque< Socket > socket, const void * data, size_t n, const sockaddr_storage * destination, size_t destination_size, size_t * sent );
bool OSSocketReceive( Opaque< Socket > socket, void * data, size_t n, sockaddr_storage * source, size_t * received );

void OSSocketListen( Opaque< Socket > socket );
Optional< Opaque< Socket > > OSSocketAccept( Opaque< Socket > socket, sockaddr_storage * address );
