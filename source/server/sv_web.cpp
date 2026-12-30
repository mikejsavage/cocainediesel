#include "server/server.h"
#include "qcommon/application.h"
#include "qcommon/fs.h"
#include "qcommon/net.h"
#include "qcommon/string.h"
#include "qcommon/threads.h"
#include "qcommon/time.h"
#include "gameshared/q_shared.h"

#include "picohttpparser/picohttpparser.h"

#include <atomic>

static constexpr Time kTimeout = Seconds( 15 );

enum HTTPResponseCode {
	HTTPResponseCode_Ok = 200,
	HTTPResponseCode_BadRequest = 400,
	HTTPResponseCode_Forbidden = 403,
	HTTPResponseCode_NotFound = 404,
};

struct HTTPResponse {
	String< 256 > headers;
	size_t headers_sent;

	FILE * file;
	size_t file_size;
	size_t file_sent;
};

struct HTTPConnection {
	bool should_close;
	bool received_request;

	TCPServerClient socket;

	Time last_activity;

	char request[ 256 ];
	size_t request_size;

	HTTPResponse response;
};

static std::atomic< bool > web_server_running = false;

static Optional< HTTPConnection > connections[ 32 ];

static ArenaAllocator web_server_arena;
static TCPServer web_server_socket;
static Opaque< Thread > web_server_thread;

static HTTPConnection * TryAllocConnection() {
	for( Optional< HTTPConnection > & con : connections ) {
		if( !con.exists ) {
			con.exists = true;
			return &con.value;
		}
	}

	return NULL;
}

static void FreeConnection( Optional< HTTPConnection > & con ) {
	Assert( con.exists );

	if( con->response.file != NULL ) {
		fclose( con->response.file );
	}

	con = NONE;
}

static const char * ResponseCodeMessage( HTTPResponseCode code ) {
	switch( code ) {
		case HTTPResponseCode_Ok: return "OK";
		case HTTPResponseCode_BadRequest: return "Bad Request";
		case HTTPResponseCode_Forbidden: return "Forbidden";
		case HTTPResponseCode_NotFound: return "Not Found";
	}

	Assert( false );
	return "";
}

static HTTPResponseCode RouteRequest( HTTPConnection * con, Span< const char > method, Span< const char > path_with_leading_slash, const phr_header * headers, size_t num_headers ) {
	for( size_t i = 0; i < num_headers; i++ ) {
		Span< const char > header = Span< const char >( headers[ i ].name, headers[ i ].name_len );
		if( StrCaseEqual( header, "Content-Length" ) ) {
			Span< const char > value = Span< const char >( headers[ i ].value, headers[ i ].value_len );
			if( Default( SpanToUnsigned< u32 >( value ), 0_u32 ) != 0 ) {
				return HTTPResponseCode_BadRequest;
			}
		}
	}

	bool head_request = StrCaseEqual( method, "HEAD" );
	if( !head_request && !StrCaseEqual( method, "GET" ) ) {
		return HTTPResponseCode_BadRequest;
	}

	TempAllocator temp = web_server_arena.temp();

	Span< const char > path = path_with_leading_slash + 1;

	// check for malicious URLs
	if( !COM_ValidateRelativeFilename( path ) ) {
		return HTTPResponseCode_Forbidden;
	}

	if( !EndsWith( path, ".cdmap.zst" ) && !EndsWith( path, APP_DEMO_EXTENSION_STR ) ) {
		return HTTPResponseCode_Forbidden;
	}

	HTTPResponse * response = &con->response;
	response->file = OpenFile( sys_allocator, temp( "{}", path ), OpenFile_Read );
	if( response->file == NULL ) {
		return HTTPResponseCode_NotFound;
	}

	response->file_size = FileSize( response->file );

	if( head_request ) {
		fclose( response->file );
		response->file_sent = response->file_size;
		response->file = NULL;
	}

	return HTTPResponseCode_Ok;
}

static void MakeResponse( HTTPConnection * con, Span< const char > method, Span< const char > path, const phr_header * request_headers, size_t num_headers ) {
	HTTPResponseCode code = RouteRequest( con, method, path, request_headers, num_headers );

	HTTPResponse * response = &con->response;
	if( response->file != NULL ) {
		Com_GGPrint( "HTTP serving file '{}' to {}", path, con->socket.address );
	}

	response->headers.clear();
	response->headers.append( "HTTP/1.1 {} {}\r\n", code, ResponseCodeMessage( code ) );
	response->headers.append( "Server: " APPLICATION "\r\n" );

	if( code == HTTPResponseCode_Ok ) {
		response->headers.append( "Content-Length: {}\r\n", response->file_size );
		response->headers.append( "Content-Disposition: attachment; filename=\"{}\"\r\n", FileName( path ) );
		response->headers += "\r\n";
	}
	else {
		String< 64 > error( "{} {}\n", code, ResponseCodeMessage( code ) );
		response->headers.append( "Content-Type: text/plain\r\n" );
		response->headers.append( "Content-Length: {}\r\n", error.length() );
		response->headers += "\r\n";
		response->headers += error;
	}

	Assert( response->headers.length() < response->headers.capacity() );
}

static void ReceiveRequest( HTTPConnection * con ) {
	if( con->received_request )
		return;

	while( true ) {
		Optional< size_t > received = TCPReceive( con->socket, con->request + con->request_size, sizeof( con->request ) - con->request_size );
		if( !received.exists ) {
			con->should_close = true;
			break;
		}
		if( *received == 0 ) {
			break;
		}

		size_t last_request_size = con->request_size;
		con->request_size += *received;

		// don't update last_activity, we want to kill the connection
		// if they don't send a request in time

		const char * method;
		size_t method_len;

		const char * path;
		size_t path_len;
		int minor_version;

		phr_header headers[ 16 ];
		size_t num_headers = ARRAY_COUNT( headers );

		ssize_t ok = phr_parse_request( con->request, con->request_size, &method, &method_len, &path, &path_len, &minor_version, headers, &num_headers, last_request_size );
		if( ok == -1 ) {
			con->should_close = true;
			break;
		}
		if( ok == -2 ) {
			if( con->request_size == sizeof( con->request ) ) {
				con->should_close = true;
				break;
			}
			continue;
		}

		MakeResponse( con,
			Span< const char >( method, method_len ),
			Span< const char >( path, path_len ),
			headers, num_headers );

		con->received_request = true;
		break;
	}
}

static Optional< size_t > SendFileChunk( TCPServerClient socket, FILE * f, size_t offset ) {
	Seek( f, offset );

	char buf[ 8192 ];
	size_t r = fread( buf, 1, sizeof( buf ), f );
	if( r < sizeof( buf ) && ferror( f ) ) {
		return NONE;
	}

	size_t sent = 0;
	while( sent < r ) {
		Optional< size_t > w = TCPSend( socket, buf + sent, r - sent );
		if( !w.exists ) {
			return NONE;
		}
		if( *w == 0 ) {
			break;
		}
		sent += *w;
	}

	return sent;
}

static void SendResponse( HTTPConnection * con, Time now ) {
	if( !con->received_request )
		return;

	HTTPResponse * response = &con->response;
	while( response->headers_sent < response->headers.length() ) {
		Optional< size_t > sent = TCPSend( con->socket, response->headers.c_str() + response->headers_sent, response->headers.length() - response->headers_sent );
		if( !sent.exists ) {
			con->should_close = true;
			return;
		}
		if( *sent == 0 ) {
			break;
		}

		response->headers_sent += *sent;
		con->last_activity = now;
	}

	if( response->headers_sent < response->headers.length() ) {
		return;
	}

	while( response->file_sent < response->file_size ) {
		Optional< size_t > sent = SendFileChunk( con->socket, response->file, response->file_sent );
		if( !sent.exists ) {
			con->should_close = true;
			return;
		}
		if( *sent == 0 ) {
			break;
		}

		response->file_sent += *sent;
		con->last_activity = now;
	}

	if( response->file_sent == response->file_size ) {
		con->should_close = true;
	}
}

static void AcceptIncomingConnections( Time now ) {
	while( true ) {
		Optional< TCPServerClient > client = TCPAccept( web_server_socket );
		if( !client.exists )
			break;

		HTTPConnection * con = TryAllocConnection();
		if( con == NULL ) {
			ShutdownTCPServerClient( client.value );
			break;
		}

		*con = {
			.socket = client.value,
			.last_activity = now,
		};
	}
}

static void WebServerFrame() {
	TracyZoneScoped;

	TCPServerClient clients[ ARRAY_COUNT( connections ) ];
	bool wait_for_read[ ARRAY_COUNT( connections ) ];
	HTTPConnection * socket_to_connection[ ARRAY_COUNT( connections ) ];
	size_t n = 0;
	for( Optional< HTTPConnection > & con : connections ) {
		if( con.exists ) {
			clients[ n ] = con->socket;
			wait_for_read[ n ] = !con->received_request;
			socket_to_connection[ n ] = &con.value;
			n++;
		}
	}

	TempAllocator temp = web_server_arena.temp();

	Time time_before_wait = Now();
	Optional< Time > shortest_timeout = NONE;
	for( Optional< HTTPConnection > & con : connections ) {
		if( con.exists ) {
			Time timeout = kTimeout - Min2( kTimeout, time_before_wait - con->last_activity );
			if( timeout < Default( shortest_timeout, kTimeout ) ) {
				shortest_timeout = timeout;
			}
		}
	}

	Optional< u32 > timeout_ms = NONE;
	if( shortest_timeout.exists ) {
		timeout_ms = shortest_timeout->flicks / ( GGTIME_FLICKS_PER_SECOND / 1000 );
	}

	bool server_ready;
	bool client_ready[ ARRAY_COUNT( connections ) ];
	WaitForTCPServer( &temp, timeout_ms, web_server_socket, &server_ready, clients, wait_for_read, n, client_ready );

	Time now = Now();

	if( server_ready ) {
		AcceptIncomingConnections( now );
	}

	for( size_t i = 0; i < n; i++ ) {
		if( client_ready[ i ] ) {
			if( wait_for_read[ i ] ) {
				ReceiveRequest( socket_to_connection[ i ] );
			}
			else {
				SendResponse( socket_to_connection[ i ], now );
			}
		}
	}

	for( Optional< HTTPConnection > & con : connections ) {
		if( !con.exists )
			continue;

		if( now > con->last_activity + kTimeout ) {
			con->should_close = true;
		}

		if( con->should_close ) {
			ShutdownTCPServerClient( con->socket );
			FreeConnection( con );
		}
	}
}

static void WebServerThread( void * param ) {
	TracyCSetThreadName( "Web server thread" );

	while( web_server_running ) {
		WebServerFrame();
	}

	for( Optional< HTTPConnection > & con : connections ) {
		if( con.exists ) {
			ShutdownTCPServerClient( con->socket );
			FreeConnection( con );
		}
	}
}

void InitWebServer() {
	web_server_running = false;

	if( !StrEqual( sv_downloadurl->value, "" ) ) {
		return;
	}

	for( Optional< HTTPConnection > & c : connections ) {
		c = NONE;
	}
	web_server_running = true;

	constexpr size_t web_server_arena_size = Kilobytes( 128 );
	void * web_server_arena_memory = sys_allocator->allocate( web_server_arena_size, 16 );
	web_server_arena = ArenaAllocator( web_server_arena_memory, web_server_arena_size );

	web_server_socket = NewTCPServer( sv_interface->value, sv_port->integer );
	web_server_thread = NewThread( WebServerThread );
}

void ShutdownWebServer() {
	if( !web_server_running )
		return;

	web_server_running = false;
	JoinThread( web_server_thread );
	ShutdownTCPServer( web_server_socket );
	Free( sys_allocator, web_server_arena.get_memory() );
}
