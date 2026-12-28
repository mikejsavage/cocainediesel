#pragma once

#include "qcommon/types.h"
#include "qcommon/array.h"

using CurlDoneCallback = void ( * )( int http_status, Span< const u8 > data );

struct CurlRequest {
	void * curl; // CURL is typedeffed to void so we can't forward declare it
	NonRAIIDynamicArray< u8 > data;
	CurlDoneCallback done_callback;
};

enum CurlRequestFamily {
	CurlRequestFamily_IPv4,
	CurlRequestFamily_IPv6,
};

void InitCurl();
void ShutdownCurl();
void PumpCurl();

void StartDownload( CurlRequest * request, const char * url, CurlDoneCallback done_callback, Optional< CurlRequestFamily > family = NONE );
void CancelDownload( CurlRequest * request );
void CancelAllDownloads();
