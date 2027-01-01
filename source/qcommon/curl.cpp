#include "qcommon/base.h"
#include "qcommon/array.h"
#include "qcommon/curl.h"

#define CURL_STATICLIB
#include "curl/curl.h"

static CURLM * curl;

// curl doesn't let you iterate over the requests attached to a CURLM so we have to do it ourselves
static NonRAIIDynamicArray< CurlRequest * > requests;

static void CheckEasyError( const char * func, CURLcode err ) {
	if( err != CURLE_OK ) {
		Fatal( "Curl error in %s: %s (%d)", func, curl_easy_strerror( err ), err );
	}
}

static void CheckMultiError( const char * func, CURLMcode err ) {
	if( err != CURLM_OK ) {
		Fatal( "Curl error in %s: %s (%d)", func, curl_multi_strerror( err ), err );
	}
}

void InitCurl() {
	TracyZoneScoped;

	curl_global_init( CURL_GLOBAL_DEFAULT );
	curl = curl_multi_init();
	if( curl == NULL ) {
		Fatal( "Couldn't init curl" );
	}

	CheckMultiError( "curl_multi_setopt", curl_multi_setopt( curl, CURLMOPT_MAX_TOTAL_CONNECTIONS, 8l ) );
}

void ShutdownCurl() {
	CancelAllDownloads();
	curl_multi_cleanup( curl );
	curl_global_cleanup();
}

template< typename T >
static void CheckedEasyOpt( CURL * request, CURLoption opt, T val ) {
	static_assert( ( !SameType< T, int > || SameType< int, long > ) );
	CheckEasyError( "curl_easy_setopt", curl_easy_setopt( request, opt, val ) );
}

static size_t CurlDataCallback( char * data, size_t size, size_t nmemb, void * user_data ) {
	CurlRequest * request = ( CurlRequest * ) user_data;
	size_t len = size * nmemb;

	constexpr size_t DOWNLOAD_MAX_SIZE = Megabytes( 50 );
	if( request->data.size() + len > DOWNLOAD_MAX_SIZE ) {
		return 0;
	}

	size_t old_size = request->data.extend( len );
	memcpy( request->data.ptr() + old_size, data, len );

	return len;
}

void PumpCurl() {
	while( true ) {
		int dont_care;
		CURLMcode ok = curl_multi_perform( curl, &dont_care );
		if( ok == CURLM_OK )
			break;
		CheckMultiError( "curl_multi_perform", ok );
	}

	while( true ) {
		int dont_care;
		CURLMsg * msg = curl_multi_info_read( curl, &dont_care );
		if( msg == NULL )
			break;

		Assert( msg->msg == CURLMSG_DONE );

		CurlRequest * request;
		CheckEasyError( "curl_easy_getinfo", curl_easy_getinfo( msg->easy_handle, CURLINFO_PRIVATE, &request ) );

		long http_status;
		CheckEasyError( "curl_easy_getinfo", curl_easy_getinfo( msg->easy_handle, CURLINFO_RESPONSE_CODE, &http_status ) );

		if( msg->data.result == CURLE_OK && http_status / 100 == 2 ) {
			request->done_callback( http_status, request->data.span() );
		}
		else {
			request->done_callback( http_status, MakeSpan( curl_easy_strerror( msg->data.result ) ).cast< const u8 >() );
		}

		CancelDownload( request );
	}
}

void StartDownload( CurlRequest * request, const char * url, CurlDoneCallback done_callback, Optional< CurlRequestFamily > family ) {
	*request = { };
	request->curl = curl_easy_init();
	if( request->curl == NULL ) {
		Fatal( "curl_easy_init" );
	}

	request->data.init( sys_allocator );
	request->done_callback = done_callback;

	CheckedEasyOpt( request->curl, CURLOPT_URL, url );
	CheckedEasyOpt( request->curl, CURLOPT_WRITEFUNCTION, CurlDataCallback );
	CheckedEasyOpt( request->curl, CURLOPT_FOLLOWLOCATION, 1l );
	CheckedEasyOpt( request->curl, CURLOPT_NOSIGNAL, 1l );
	CheckedEasyOpt( request->curl, CURLOPT_CONNECTTIMEOUT, 10l );
	CheckedEasyOpt( request->curl, CURLOPT_LOW_SPEED_TIME, 10l );
	CheckedEasyOpt( request->curl, CURLOPT_LOW_SPEED_LIMIT, 10l );

	if( family.exists ) {
		curl_easy_setopt( request->curl, CURLOPT_IPRESOLVE, family.value == CurlRequestFamily_IPv4 ? CURL_IPRESOLVE_V4 : CURL_IPRESOLVE_V6 );
	}

	CheckedEasyOpt( request->curl, CURLOPT_WRITEDATA, request );
	CheckedEasyOpt( request->curl, CURLOPT_PRIVATE, request );

	CheckMultiError( "curl_multi_add_handle", curl_multi_add_handle( curl, request->curl ) );
}

void CancelDownload( CurlRequest * request ) {
	CheckMultiError( "curl_multi_remove_handle", curl_multi_remove_handle( curl, request->curl ) );
	curl_easy_cleanup( request );
	request->data.shutdown();
}

void CancelAllDownloads() {
	for( CurlRequest * request : requests ) {
		CancelDownload( request );
	}
}
