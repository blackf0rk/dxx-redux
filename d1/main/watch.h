/*
 * Watch mode (-watch): open straight into a netgame as an observer, found through the tracker.
 */

#ifndef _WATCH_H
#define _WATCH_H

#ifdef USE_UDP

// Opens the watch screen in place of the main menu
void watch_start(void);

// The in-game menu (Esc) in watch mode: switch games or quit
void watch_game_menu(void);

// The host turned us away or dropped us: don't go straight back to that game
void watch_turned_away(void);

// Once a frame in the game: talks to the watch app (-watch_control)
void watch_frame(void);

// The view's turn away from the followed pilot's (the app's mouse look), or zero
struct vms_angvec;
void watch_look(struct vms_angvec *a);

#endif

#endif
