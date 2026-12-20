// WinPixEventRuntime's pix.h for the MinGW cross-build: PIX markers compile away.
#pragma once
#define PIX_COLOR(r, g, b) 0u
#define PIX_COLOR_DEFAULT 0u
#define PIXBeginEvent(...) ((void)0)
#define PIXEndEvent(...) ((void)0)
#define PIXSetMarker(...) ((void)0)
