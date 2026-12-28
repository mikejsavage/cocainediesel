#pragma once

#include "qcommon/types.h"
#include "qcommon/net.h"

struct ServerBrowserEntry {
	NetAddress address;
	char name[ 128 ];
	char map[ 64 ];
	int ping;
	int num_players;
	int max_players;
};

void InitServerBrowser();
void ShutdownServerBrowser();

Span< const ServerBrowserEntry > GetServerBrowserEntries();
void RefreshServerBrowser();

struct msg_t;
void ParseGameServerResponse( msg_t * msg, const NetAddress & address );
