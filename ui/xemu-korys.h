/*
 * korys kool konsoles: the glue between xemu and the family's Mac app
 * (common/DESIGN.md: "Menus", "Controllers", "Rumble").
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#ifndef XEMU_KORYS_H
#define XEMU_KORYS_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* What the Mac menu bar asks for. Menu items arrive on the Cocoa side
 * without xemu's lock held, so they are queued and done by the home screen
 * in xemu's own UI loop (ui/xui/home.cc). */
enum KorysMenuAction {
    KORYS_MENU_NONE,
    KORYS_MENU_SETTINGS,
    KORYS_MENU_OPEN_GAME,
    KORYS_MENU_PAUSE,
    KORYS_MENU_RESTART,
    KORYS_MENU_SAVE_STATE,
    KORYS_MENU_LOAD_STATE,
    KORYS_MENU_HOME,
    KORYS_MENU_RUMBLE,
    KORYS_MENU_CONTROLLER_SETTINGS,
    KORYS_MENU_FULL_SCREEN,
};

/* Implemented in ui/xui/home.cc: safe to call from any thread */
void korys_menu_post(int action);
bool korys_menu_playing(void);   /* a game runs (the Game menu works) */
bool korys_menu_paused(void);    /* "Pause" reads "Resume" */
bool korys_menu_has_state(void); /* this game has a saved state to load */
bool korys_menu_rumble(void);    /* Controls > Rumble is ticked */
char *korys_menu_players(void);  /* "Player 1: ‹name›" lines; free() it */
const char *korys_app_name(void);
const char *korys_settings_dir(void);

/* Implemented in ui/xui/home.cc: a controller joined or left a player slot
 * (status line on Home + play log). Called from xemu's UI loop. */
void korys_controller_event(int player, const char *name, bool connected);

/* Implemented in ui/xemu-input.c: Controls > Rumble, for every controller */
bool xemu_input_rumble_all(void);
void xemu_input_set_rumble_all(bool on);

/* Implemented in ui/xemu.c: true when jungleLauncher opened the app with a
 * game (KONSOLE_PLAY). The window then has no frame and covers the whole
 * screen, and the Mac's own full screen is never used. */
bool xemu_from_launcher(void);

#ifdef __APPLE__
/* Implemented in ui/xemu-mac-menu.m: the family's menu bar at the top of
 * the screen, in place of SDL's. Call on the main thread. */
void xemu_mac_menu_install(void);
/* The Dock and the menu bar stay away until the mouse goes to the edge of
 * the screen (for the window that covers the screen). */
void xemu_mac_hide_bars(void);
/* The strip at the top of a MacBook's screen that the camera notch cuts
 * into, in points (0 on a screen without one). */
int xemu_mac_top_strip(void);
/* True while the controller's two small middle buttons (View + Menu) are
 * both held: a second of that puts the game away (ui/xui/home.cc). */
bool xemu_mac_combo_held(void);
#else
static inline bool xemu_mac_combo_held(void) { return false; }
static inline void xemu_mac_hide_bars(void) {}
static inline int xemu_mac_top_strip(void) { return 0; }
#endif

#ifdef __cplusplus
}
#endif

#endif
