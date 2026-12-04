/*
 * Watch mode (-watch): open straight into a netgame as an observer, found through the tracker.
 * Join mode (-join): the same, into one game as the pilot, for the Descent Connect app.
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

// Once a frame, just after it's drawn: where the pilots are in it, for the app's markers
void watch_marks(void);
struct object;
struct vms_vector;
void watch_steady(struct object *viewer, struct vms_vector *off);

// For testing (-autopilot): a pilot's ship flies itself around the level and fights whoever it meets
void watch_autopilot(void);

// For testing (-autohost, -autojoin): presses Enter, as if typed, for a menu to go on by itself
void watch_press_enter(void);
void watch_auto_start(void);
void watch_scores(int on);
void watch_chat(int pnum, const char *text);
void watch_obs_chat(const char *text);
struct object;
void watch_shot(const struct object *shooter, int weapon_id);
void watch_damage(int victim, fix amount, int killer_type, int killer_id, int damage_type, int source_id);
void watch_kill(int killer, int killed);
// A message box the app says instead (watching; joining, before the game: -join). Returns 1 if it did.
int watch_notice(const char *title, const char *text, int nchoices);
// What getting the mission from DMDB is up to, for the app; NULL when done. Returns 1 when the app said to quit.
int watch_progress(const char *a, const char *b);
// Each frame of the lobby screen, joining (-join): returns 1 when the app said to leave
int watch_lobby(void);

#endif

#endif
