#ifndef GAME_PICKER_H
#define GAME_PICKER_H

#include <switch.h>
#include <SDL2/SDL.h>

extern u64 cur_progid;
extern AccountUid userID;

#define RENPY_GAMES_DIR   "sdmc:/renpy/"
#define GODOT_GAMES_DIR   "sdmc:/godot/"
#define ENGINES_DIR		  "sdmc:/switch/engines/"

/* Engine loaders on SD card — deploy alongside game_picker.nro */
#define RENPY_NRO  ENGINES_DIR "renpy_loader.nro"
#define GODOT3_NRO ENGINES_DIR "godot3_loader.nro"
#define GODOT4_NRO ENGINES_DIR "godot4_loader.nro"

int game_picker_run(void);
SDL_Texture *load_selected_game_splash(SDL_Renderer *ren);

extern int RENPY_FOUND;
extern int GODOT3_FOUND;
extern int GODOT4_FOUND;

#endif
