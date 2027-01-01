#pragma once

#include "qcommon/types.h"
#include "qcommon/net.h"

struct ServerBrowserEntry {
	NetAddress address;
	char name[ 128 ];
	char map[ 64 ];
	u16 ping;
	u8 num_players;
	u8 max_players;
};

void InitServerBrowser();
void ShutdownServerBrowser();

Span< const ServerBrowserEntry > GetServerBrowserEntries();
void RefreshServerBrowser();

struct msg_t;
void ParseServerInfo( msg_t * msg, const NetAddress & address );
