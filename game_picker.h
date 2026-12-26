#ifndef GAME_PICKER_H
#define GAME_PICKER_H

#include <switch.h>
#include <SDL2/SDL.h>

extern u64 cur_progid;
extern AccountUid userID;

#define RENPY_GAMES_DIR   "sdmc:/renpy/"
#define GODOT_GAMES_DIR   "sdmc:/godot/"
#define RENPY_GAMES_DIR_ALT "sdmc:/renpy_alt/"   /* hidden library: L3 + - toggles */
#define GODOT_GAMES_DIR_ALT "sdmc:/godot_alt/"
#define ENGINES_DIR		  "sdmc:/switch/engines/"

/* Engine loaders on SD card — deploy alongside game_picker.nro */
#define RENPY_NRO  ENGINES_DIR "renpy_loader.nro"
#define GODOT3_NRO ENGINES_DIR "godot3_loader.nro"
#define GODOT4_NRO ENGINES_DIR "godot4_loader.nro"
/* Godot 4 built with C#/.NET (module_mono_enabled=yes, mono-nx), for C# games.
   Needs the .NET 9 class library on the SD card as well (DOTNET_CORELIB). */
#define GODOT4_MONO_NRO ENGINES_DIR "godot4_mono_loader.nro" /* No longer used: godot4_loader.nro includes .NET (2026-11). */
#define DOTNET_CORELIB "sdmc:/switch/godot4/dotnet/framework/System.Private.CoreLib.dll"
/* Godot 3 C# games share that class library. */

int game_picker_run(void);
SDL_Texture *load_selected_game_splash(SDL_Renderer *ren);

extern int RENPY_FOUND;
extern int GODOT3_FOUND;
extern int GODOT4_FOUND;
extern int GODOT4_MONO_FOUND;

#endif
