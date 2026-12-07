/* A computer opponent for Descent Connect (-bot), and the replay dump its numbers were measured from (-bot_dump) */

#ifndef _BOT_H
#define _BOT_H

#include "pstypes.h"
#include "vecmat.h"

// Whether a pilot is a bot (-bot, or the test autopilot): its game sends rank 0 (GetMyNetRanking, multi.c), which no
// real pilot's game sends (they send 1 to 9), and every game passes it on as it is (ClipRank keeps 0..9), so the other
// pilots, observers (the state the app's sent, watch.c) and recordings (watch.c, NDW_GAME) can tell
extern int bot_is_pilot_bot(int pnum);

extern void bot_frame(void);                 // the bot's own controls, each frame (watch_autopilot)
extern void bot_dump_replay(void);           // -bot_dump: write every frame of the replay opened (-watch_demo), then quit
extern void bot_dump_line(const unsigned char *data, int len); // the recording's lines (kills, stats) as they're read
extern int bot_dumping(void);

// A one-off sound the game is making (digiobj.c): the bot may hear it
extern void bot_hear(int soundnum, int objnum, int segnum, const vms_vector *pos, fix max_volume, fix max_distance);

// A chat message (multi.c): from a pilot (their number), or an observer's (from_observer: the text is theirs, after
// their name). "BOT: time out" (or the bot's name, or "all") and it holds still, firing at nothing, till "BOT: go".
extern void bot_chat(int sender, const char *text, int from_observer);

#endif
