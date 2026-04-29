// This file is part of SuperTuxKart.
//
// SuperTuxKart is free software; you can redistribute it and/or modify it
// under the terms of the GNU General Public License as published by the
// Free Software Foundation; either version 3 of the License, or (at your
// option) any later version.
//
// Small SDL bridge into the normal SuperTuxKart main.

#include "SDL.h"

extern "C" int stk_main(int argc, char** argv);

extern "C" int SDL_main(int argc, char** argv)
{
	SDL_SetMainReady();

	if (argc <= 0 || argv == nullptr || argv[0] == nullptr)
	{
		static char app_name[] = "supertuxkart-uwp";
		static char* fallback_argv[] = { app_name, nullptr };
		return stk_main(1, fallback_argv);
	}

	return stk_main(argc, argv);
}
