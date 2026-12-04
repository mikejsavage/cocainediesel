#include "qcommon/types.h"

void Con_Init();
void Con_Shutdown();

void Con_Print( Span< const char > str );
void Con_Clear();
void Con_Draw();

void Con_ToggleConsole();
void Con_Close();
