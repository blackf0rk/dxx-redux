/*
 * Watch mode (-watch): open straight into a netgame as an observer, found through the tracker.
 * Join mode (-join): the same, into one game as the pilot, for the Descent Connect app.
 */

#ifndef _WATCH_H
#define _WATCH_H

#ifdef USE_UDP

// Opens the watch screen in place of the main menu
void watch_start(void);

// Watching (not joining to play): the observer's own name, which it gives the host. An observer has no pilot's slot in
// the game, so the game never puts this in one (change_playernum_to). Otherwise NULL.
const char *watch_observer_name(void);

// The in-game menu (Esc) in watch mode: switch games or quit
void watch_game_menu(void);

// The host turned us away or dropped us: don't go straight back to that game
void watch_turned_away(int reason);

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
void watch_auto_pilot(void); // the -pilot, made with the game's defaults if there's none yet (before the main menu)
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

// Recording a game watched (-watch_record) and replaying it (-watch_demo): newdemo.c calls these
void watch_record_start(void);                                    // a recording starts
void watch_record_frame(void);                                    // each frame recorded: the pilots' state
int watch_replaying(void);                                        // whether this is a -watch_demo replay
void watch_replay_event(int what, const unsigned char *data, int len); // one of the recording's own events
void watch_record_name(char *name, int size);                     // what to call the recording when it ends
void watch_record_done(const char *filename);                     // it's saved, as this file
void watch_replay_link_camera(void);                              // each frame read: the camera back in the mine
struct vms_vector;
void watch_record_sound(int soundnum, int signature, int segnum, const struct vms_vector *pos, fix max_volume, fix max_distance);
int watch_replay_closing(void);                                   // the replay is ending (not just the recording)
fix watch_replay_scale(fix frame_time);                           // a frame's recorded time, at the replay's speed
void watch_replay_frame(void);                                    // after each frame played: the camera
int watch_replay_key(int key);                                    // a key pressed in the replay; 1 if taken

#else

#define watch_record_frame()
#define watch_replaying() 0
#define watch_replay_event(what, data, len)
#define watch_replay_link_camera()
#define watch_record_sound(soundnum, signature, segnum, pos, max_volume, max_distance)
#define watch_replay_closing() 0
#define watch_replay_scale(t) (t)
#define watch_replay_frame()
#define watch_replay_key(key) 0

#endif

#endif
