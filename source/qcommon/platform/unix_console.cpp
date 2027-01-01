#include "qcommon/platform.h"

#if PLATFORM_UNIX

#include <sys/types.h>
#include <sys/time.h>
#include <unistd.h>

#include "qcommon/qcommon.h"

static bool stdin_active = true;

Span< const char > Sys_ConsoleInput( char * buf, size_t n ) {
	if( !stdin_active ) {
		return { };
	}

	fd_set fdset;
	FD_ZERO( &fdset );
	FD_SET( 0, &fdset ); // stdin
	struct timeval no_timeout = { };
	if( select( 1, &fdset, NULL, NULL, &no_timeout ) == -1 || !FD_ISSET( 0, &fdset ) ) {
		return { };
	}

	ssize_t len = read( 0, text, sizeof( text ) );
	if( len == 0 ) { // eof
		Com_Printf( "EOF from stdin, console input disabled...\n" );
		stdin_active = false;
		return { };
	}

	if( len < 0 ) {
		return { };
	}

	return Span< const char >( buf, len );
}

#endif // #if PLATFORM_UNIX
