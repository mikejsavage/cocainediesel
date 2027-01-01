#include "qcommon/platform.h"

#if PLATFORM_WINDOWS

#include "qcommon/platform/windows_mini_windows_h.h"

#include "qcommon/types.h"
#include "qcommon/array.h"

Span< const char > Sys_ConsoleInput( char * buf, size_t n ) {
	static BoundedDynamicArray< WCHAR, 256 > text = { };
	Assert( n >= text.capacity() );

	HANDLE input = GetStdHandle( STD_INPUT_HANDLE );
	HANDLE output = GetStdHandle( STD_OUTPUT_HANDLE );

	if( input == NULL || output == NULL ) {
		return { };
	}

	while( true ) {
		DWORD events;
		if( !GetNumberOfConsoleInputEvents( input, &events ) ) {
			FatalGLE( "GetNumberOfConsoleInputEvents" );
		}
		if( events == 0 ) {
			break;
		}

		INPUT_RECORD rec;
		DWORD num_read;
		if( !ReadConsoleInput( input, &rec, 1, &num_read ) ) {
			FatalGLE( "ReadConsoleInput" );
		}
		if( num_read != 1 ) {
			FatalGLE( "ReadConsoleInput num_read" );
		}

		if( rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown ) {
			continue;
		}

		WCHAR ch = rec.Event.KeyEvent.uChar.UnicodeChar;
		DWORD written;
		switch( ch ) {
			case L'\r':
				WriteConsoleW( output, L"\r\n", 2, &written, NULL );
				if( text.size() > 0 ) {
					int converted = WideCharToMultiByte( CP_UTF8, 0, text.ptr(), text.size(), buf, n, NULL, NULL );
					text.clear();
					return Span< const char >( buf, converted );
				}
				break;

			case VK_BACK:
				if( text.size() > 0 ) {
					text.pop();
					WriteConsoleW( output, L"\b \b", 3, &written, NULL );
				}
				break;

			default:
				if( ch >= L' ' && text.add( ch ) ) {
					WriteConsoleW( output, &ch, 1, &written, NULL );
				}
				break;
		}
	}

	return { };
}

#endif // #if PLATFORM_WINDOWS
