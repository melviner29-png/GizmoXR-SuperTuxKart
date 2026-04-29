// This file is part of SuperTuxKart.
//
// SuperTuxKart is free software; you can redistribute it and/or modify it
// under the terms of the GNU General Public License as published by the
// Free Software Foundation; either version 3 of the License, or (at your
// option) any later version.
//
// UWP entry point for the Xbox package.

#include <Windows.h>

#include "SDL.h"
#include "SDL_main.h"

extern "C" int SDL_main(int argc, char** argv);

int CALLBACK WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
{
	return SDL_WinRTRunApp(SDL_main, nullptr);
}
