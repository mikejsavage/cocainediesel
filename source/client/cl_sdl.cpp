#include "client/client.h"
#include "client/icon.h"
#include "client/keys.h"
#include "client/audio/backend.h"
#include "client/platform/api.h"
#include "client/platform/renderdoc.h"
#include "qcommon/array.h"
#include "qcommon/time.h"
#include "qcommon/version.h"

#include "imgui/imgui.h"
#include "imgui/imgui_internal.h"
#include "imgui/imgui_impl_sdl3.h"

#define SDL_MAIN_USE_CALLBACKS
#include "sdl/SDL3/SDL_audio.h"
#include "sdl/SDL3/SDL_events.h"
#include "sdl/SDL3/SDL_init.h"
#include "sdl/SDL3/SDL_main.h"
#include "sdl/SDL3/SDL_mouse.h"
#include "sdl/SDL3/SDL_video.h"

#include "stb/stb_image.h"

static SDL_Window * window;

const bool is_dedicated_server = false;

static bool route_inputs_to_imgui;

static int framebuffer_width, framebuffer_height;
static bool window_minimized;
static float content_scale;

template< typename R = bool, typename F, typename... Rest >
static R TrySDLImpl( const char * function_name, F f, const Rest & ... args ) {
	R res = f( args... );
	if( !res ) {
		Fatal( "%s: %s", function_name, SDL_GetError() );
	}
	return res;
}

#define TrySDL( f, ... ) TrySDLImpl( #f, f, ##__VA_ARGS__ )
#define TrySDLR( R, f, ... ) TrySDLImpl< R >( #f, f, ##__VA_ARGS__ )

static SDL_DisplayID DisplayIndexToID( int monitor ) {
	int num_monitors;
	SDL_DisplayID * monitors = TrySDLR( SDL_DisplayID *, SDL_GetDisplays, &num_monitors );
	defer { SDL_free( monitors ); };
	return monitors[ monitor < num_monitors ? monitor : 0 ];
}

SDL_Window * CreateWindow( WindowMode mode ) {
	TracyZoneScoped;

	SDL_PropertiesID props = TrySDLR( SDL_PropertiesID, SDL_CreateProperties );
	defer { SDL_DestroyProperties( props ); };

	constexpr const char * graphics_api = IFDEF( PLATFORM_MACOS ) && false ? SDL_PROP_WINDOW_CREATE_METAL_BOOLEAN : SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN;

	TrySDL( SDL_SetStringProperty, props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, APPLICATION );
	TrySDL( SDL_SetBooleanProperty, props, graphics_api, true );
	TrySDL( SDL_SetBooleanProperty, props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true );
	TrySDL( SDL_SetBooleanProperty, props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true );

	SDL_DisplayID monitor = DisplayIndexToID( mode.monitor );

	if( mode.fullscreen ) {
		TrySDL( SDL_SetBooleanProperty, props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true );
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_UNDEFINED_DISPLAY( monitor ) );
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_UNDEFINED_DISPLAY( monitor ) );
	}
	else {
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_X_NUMBER, mode.x == -1 ? SDL_WINDOWPOS_CENTERED : mode.x );
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, mode.y == -1 ? SDL_WINDOWPOS_CENTERED : mode.y );
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, mode.width );
		TrySDL( SDL_SetNumberProperty, props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, mode.height );
	}

	window = TrySDLR( SDL_Window *, SDL_CreateWindowWithProperties, props );

	TrySDL( SDL_GetWindowSizeInPixels, window, &framebuffer_width, &framebuffer_height );
	window_minimized = false;
	content_scale = TrySDLR( float, SDL_GetWindowDisplayScale, window );

	{
		TracyZoneScopedN( "Set window icon" );

		int w, h;
		u8 * pixels = stbi_load_from_memory( icon_png, icon_png_len, &w, &h, NULL, 4 );
		Assert( pixels != NULL );
		SDL_Surface * icon = TrySDLR( SDL_Surface *, SDL_CreateSurfaceFrom, w, h, SDL_PIXELFORMAT_RGBA32, pixels, w * 4 );
		TrySDL( SDL_SetWindowIcon, window, icon );
		SDL_DestroySurface( icon );
		stbi_image_free( pixels );
	}

	return window;
}

void DestroyWindow() {
	TracyZoneScoped;
	SDL_DestroyWindow( window );
}

void GetFramebufferSize( u32 * width, u32 * height, bool * minimized ) {
	*width = Max2( 0, framebuffer_width );
	*height = Max2( 0, framebuffer_height );
	*minimized = window_minimized || framebuffer_width < 1 || framebuffer_height < 1;
}

float GetContentScale() {
	return content_scale;
}

void FlashWindow() {
	SDL_FlashWindow( window, SDL_FLASH_UNTIL_FOCUSED );
}

// top secret SDL API
// obviously you can write this yourself but not without allocating
extern "C" int SDL_GetDisplayIndex( SDL_DisplayID displayID );

WindowMode GetWindowMode() {
	if( HasAllBits( SDL_GetWindowFlags( window ), SDL_WINDOW_FULLSCREEN ) ) {
		int monitor = 0;
		const SDL_DisplayMode * fullscreen = SDL_GetWindowFullscreenMode( window );
		if( fullscreen != NULL ) {
			monitor = SDL_GetDisplayIndex( fullscreen->displayID );
		}
		else {
			int window_x, window_y;
			TrySDL( SDL_GetWindowPosition, window, &window_x, &window_y );

			int num_monitors;
			SDL_DisplayID * monitors = SDL_GetDisplays( &num_monitors );
			defer { SDL_free( monitors ); };

			for( int i = 0; i < num_monitors; i++ ) {
				SDL_Rect rect;
				TrySDL( SDL_GetDisplayBounds, monitors[ i ], &rect );
				if( rect.x == window_x && rect.y == window_y ) {
					monitor = i;
					break;
				}
			}
		}

		return {
			.fullscreen = true,
			.monitor = monitor,
		};
	}

	WindowMode mode = { .fullscreen = false };
	TrySDL( SDL_GetWindowPosition, window, &mode.x, &mode.y );
	TrySDL( SDL_GetWindowSizeInPixels, window, &mode.width, &mode.height );
	return mode;
}

void SetWindowMode( WindowMode mode ) {
	if( mode.fullscreen ) {
		SDL_DisplayID monitor = DisplayIndexToID( mode.monitor );
		const SDL_DisplayMode * desktop_mode = TrySDLR( const SDL_DisplayMode *, SDL_GetDesktopDisplayMode, monitor );
		TrySDL( SDL_SetWindowFullscreen, window, true );
		TrySDL( SDL_SetWindowFullscreenMode, window, desktop_mode );
	}
	else {
		TrySDL( SDL_SetWindowFullscreen, window, false );
		TrySDL( SDL_SetWindowSize, window, mode.width, mode.height );
		TrySDL( SDL_SetWindowPosition, window, mode.x == -1 ? SDL_WINDOWPOS_CENTERED : mode.x, mode.y == -1 ? SDL_WINDOWPOS_CENTERED : mode.y );
	}
}

bool IsWindowFocused() {
	return HasAllBits( SDL_GetWindowFlags( window ), SDL_WINDOW_INPUT_FOCUS );
}

Vec2 GetJoystickMovement() {
	return ImGui::GetKeyMagnitude2d( ImGuiKey_GamepadLStickLeft, ImGuiKey_GamepadLStickRight, ImGuiKey_GamepadLStickDown, ImGuiKey_GamepadLStickUp );
}

static Vec2 relative_mouse_movement;

Vec2 GetRelativeMouseMovement() {
	return relative_mouse_movement;
}

Optional< Key > KeyFromSDL( SDL_Scancode sdl );
static void OnKeyPressed( const SDL_KeyboardEvent & e ) {
	if( e.repeat )
		return;

	// break bools
	if( e.scancode == SDL_SCANCODE_F1 ) break1 = e.down;
	if( e.scancode == SDL_SCANCODE_F2 ) break2 = e.down;
	if( e.scancode == SDL_SCANCODE_F3 ) break3 = e.down;
	if( e.scancode == SDL_SCANCODE_F4 ) break4 = e.down;

	// console key
	if( e.scancode == SDL_SCANCODE_GRAVE ) {
		if( e.down ) {
			Con_ToggleConsole();
		}
		return;
	}

	// renderdoc uses F12 to trigger a capture
	if( e.scancode == SDL_SCANCODE_F12 && RunningInRenderDoc() ) {
		return;
	}

	Optional< Key > key = KeyFromSDL( e.scancode );
	if( !key.exists )
		return;

	bool is_f_key = key.value >= Key_F1 && key.value <= Key_F12;
	if( !route_inputs_to_imgui || is_f_key ) {
		KeyEvent( key.value, e.down );
	}
}

static void OnMouseClicked( const SDL_MouseButtonEvent & e ) {
	if( route_inputs_to_imgui )
		return;

	Key key;
	switch( e.button ) {
		case SDL_BUTTON_LEFT: key = Key_MouseLeft; break;
		case SDL_BUTTON_RIGHT: key = Key_MouseRight; break;
		case SDL_BUTTON_MIDDLE: key = Key_MouseMiddle; break;
		case SDL_BUTTON_X1: key = Key_Mouse4; break;
		case SDL_BUTTON_X2: key = Key_Mouse5; break;
		case SDL_BUTTON_X2 + 1: key = Key_Mouse6; break;
		case SDL_BUTTON_X2 + 2: key = Key_Mouse7; break;
		default: return;
	}

	KeyEvent( key, e.down );
}

static void OnMouseMoved( const SDL_MouseMotionEvent & e ) {
	if( !route_inputs_to_imgui ) {
		relative_mouse_movement += Vec2( e.xrel, e.yrel );
	}
}

static void OnScroll( const SDL_MouseWheelEvent & e ) {
	if( !route_inputs_to_imgui && e.y != 0 ) {
		Key key = e.y > 0 ? Key_MouseWheelUp : Key_MouseWheelDown;
		KeyEvent( key, true );
		KeyEvent( key, false );
	}
}

static void OnWindowResizedOrMoved( const SDL_WindowEvent & e ) {
	if( e.type != SDL_EVENT_WINDOW_RESIZED || ( e.data1 > 0 && e.data2 > 0 ) ) {
		TempAllocator temp = cls.frame_arena.temp();
		Cvar_Set( "vid_mode", temp.sv( "{}", GetWindowMode() ) );
		vid_mode->modified = false;
	}
}

static void OnFramebufferResized( const SDL_WindowEvent & e ) {
	framebuffer_width = e.data1;
	framebuffer_height = e.data2;
}

static void InputFrame() {
	// route inputs
	route_inputs_to_imgui = false;

	const ImGuiContext * ctx = ImGui::GetCurrentContext();
	for( const ImGuiWindow * w : ctx->Windows ) {
		if( w->Active && w->ParentWindow == NULL && ( w->Flags & ImGuiWindowFlags_Interactive ) != 0 ) {
			route_inputs_to_imgui = true;
			break;
		}
	}

	// grab cursor
	if( route_inputs_to_imgui ) {
		TrySDL( SDL_SetWindowRelativeMouseMode, window, false );
		AllKeysUp();
	}
	else {
		TrySDL( SDL_SetWindowRelativeMouseMode, window, true );
	}
}

/*
 * audio
 */

static SDL_AudioStream * sdl_audio;

Span< Span< const char > > GetAudioDeviceNames( TempAllocator * temp ) {
	NonRAIIDynamicArray< Span< const char > > names( temp );

	int num_devices;
	SDL_AudioDeviceID * devices = TrySDLR( SDL_AudioDeviceID *, SDL_GetAudioPlaybackDevices, &num_devices );
	defer { SDL_free( devices ); };

	for( int i = 0; i < num_devices; i++ ) {
		const char * name = TrySDLR( const char *, SDL_GetAudioDeviceName, devices[ i ] );
		names.add( CloneSpan( temp, MakeSpan( name ) ) );
	}

	return names.span();
}

static void SDLCALL SDLAudioCallback( void * userdata, SDL_AudioStream * stream, int additional_amount, int total_amount ) {
	AudioBackendCallback callback = AudioBackendCallback( userdata );

	Vec2 samples[ 4096 ];
	size_t num_samples = additional_amount / sizeof( Vec2 );

	for( size_t i = 0; i < num_samples; i += ARRAY_COUNT( samples ) ) {
		Span< Vec2 > chunk = Span< Vec2 >( samples, Min2( num_samples - i, ARRAY_COUNT( samples ) ) );
		callback( chunk );
		TrySDL( SDL_PutAudioStreamData, stream, chunk.ptr, chunk.num_bytes() );
	}
}

bool InitAudioDevice( const char * preferred_device, AudioBackendCallback callback ) {
	TracyZoneScoped;

	SDL_AudioSpec sdl_audio_spec = {
		.format = SDL_AUDIO_F32,
		.channels = 2,
		.freq = AUDIO_BACKEND_SAMPLE_RATE,
	};

	SDL_AudioDeviceID id = SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK;
	if( !StrEqual( preferred_device, "" ) ) {
		int num_devices;
		SDL_AudioDeviceID * devices = TrySDLR( SDL_AudioDeviceID *, SDL_GetAudioPlaybackDevices, &num_devices );
		defer { SDL_free( devices ); };

		for( int i = 0; i < num_devices; i++ ) {
			const char * name = TrySDLR( const char *, SDL_GetAudioDeviceName, devices[ i ] );
			if( StrEqual( name, preferred_device ) ) {
				id = devices[ i ];
				break;
			}
		}

		if( id == SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK ) {
			Com_Printf( S_COLOR_YELLOW "Can't find audio device %s, using default\n", preferred_device );
		}
	}

	sdl_audio = SDL_OpenAudioDeviceStream( id, &sdl_audio_spec, SDLAudioCallback, ( void * ) callback );
	if( sdl_audio == NULL ) {
		Com_Printf( S_COLOR_RED "Can't open audio device: %s\n", SDL_GetError() );
		return false;
	}

	TrySDL( SDL_ResumeAudioStreamDevice, sdl_audio );

	return true;
}

void ShutdownAudioDevice() {
	TracyZoneScoped;
	SDL_DestroyAudioStream( sdl_audio );
}

/*
 * main
 */

static Time last_frame_time;

SDL_AppResult SDL_AppInit( void ** appstate, int argc, char ** argv ) {
	InitClientPlatform();
	InitRenderDoc();

	{
		TracyZoneScopedN( "Init SDL" );
		TrySDL( SDL_SetAppMetadata, APPLICATION, APP_VERSION, "fun.cocainediesel" );
		TrySDL( SDL_Init, SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD );
	}

	Con_Init();
	Qcommon_Init( argc, argv );

	relative_mouse_movement = Vec2( 0.0f );
	last_frame_time = Now();

	return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppEvent( void * appstate, SDL_Event * event ) {
	ImGui_ImplSDL3_ProcessEvent( event );

	switch( event->type ) {
		case SDL_EVENT_QUIT:
			return SDL_APP_SUCCESS;

		case SDL_EVENT_KEY_DOWN:
		case SDL_EVENT_KEY_UP:
			OnKeyPressed( event->key );
			break;

		case SDL_EVENT_MOUSE_MOTION:
			OnMouseMoved( event->motion );
			break;

		case SDL_EVENT_MOUSE_BUTTON_DOWN:
		case SDL_EVENT_MOUSE_BUTTON_UP:
			OnMouseClicked( event->button );
			break;

		case SDL_EVENT_MOUSE_WHEEL:
			OnScroll( event->wheel );
			break;

		case SDL_EVENT_WINDOW_MOVED:
		case SDL_EVENT_WINDOW_RESIZED:
			OnWindowResizedOrMoved( event->window );
			break;

		case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
			if( event->window.data1 == 0 ) Breakpoint();
			OnFramebufferResized( event->window );
			break;

		case SDL_EVENT_WINDOW_MINIMIZED:
		case SDL_EVENT_WINDOW_RESTORED:
			window_minimized = event->type == SDL_EVENT_WINDOW_MINIMIZED;
			break;

		default: break;
	}

	return SDL_APP_CONTINUE;
}

SDL_AppResult SDL_AppIterate( void * appstate ) {
	Time dt_ms = { };
	{
		TracyZoneScopedNC( "Interframe", TracyColorWait );
		Time dt = { };
		while( dt < Milliseconds( 1 ) ) {
			dt = Now() - last_frame_time;
		}
		dt_ms = dt - ( dt % Milliseconds( 1 ) );
		last_frame_time += dt_ms;
	}

	InputFrame();

	if( !Qcommon_Frame( dt_ms.flicks / ( GGTIME_FLICKS_PER_SECOND / 1000 ) ) ) {
		return SDL_APP_SUCCESS;
	}

	relative_mouse_movement = Vec2( 0.0f );
	return SDL_APP_CONTINUE;
}

void SDL_AppQuit( void * appstate, SDL_AppResult result ) {
	Qcommon_Shutdown();
	SDL_Quit();
	ShutdownClientPlatform();
}
