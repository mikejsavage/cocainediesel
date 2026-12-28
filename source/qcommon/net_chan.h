#pragma once

#include "qcommon/types.h"
#include "qcommon/net.h"

struct netchan_t {
	int dropped;                // between last packet and previous

	IPAndPort remoteAddress;
	u64 session_id;

	// sequencing variables
	int incomingSequence;
	int incoming_acknowledged;
	int outgoingSequence;

	// incoming fragment assembly buffer
	int fragmentSequence;
	size_t fragmentLength;
	uint8_t fragmentBuffer[MAX_MSGLEN];

	// outgoing fragment buffer
	// we need to space out the sending of large fragmented messages
	bool unsentFragments;
	size_t unsentFragmentStart;
	size_t unsentLength;
	uint8_t unsentBuffer[MAX_MSGLEN];
	bool unsentIsCompressed;
};

void Netchan_Init();
void Netchan_Shutdown();
void Netchan_Setup( netchan_t * chan, const IPAndPort & address, u64 session_id );
bool Netchan_Process( netchan_t * chan, msg_t * msg );
bool Netchan_Transmit( UDPSocket socket, netchan_t * chan, msg_t * msg );
bool Netchan_PushAllFragments( UDPSocket socket, netchan_t * chan );
bool Netchan_TransmitNextFragment( UDPSocket socket, netchan_t * chan );
void Netchan_CompressMessage( msg_t * msg );
bool Netchan_DecompressMessage( msg_t * msg );

[[gnu::format( printf, 3, 4 )]] void Netchan_OutOfBandPrint( UDPSocket socket, const IPAndPort & address, const char * format, ... );
