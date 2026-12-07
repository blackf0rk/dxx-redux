/*
 * DMDB, the Descent Mission Database (https://descentmissiondb.com): fetching a netgame's mission
 * when the joining player doesn't have it.
 */

#ifndef _DMDB_H
#define _DMDB_H

#include "pstypes.h"

#ifdef USE_DMDB
// Looks up the mission named mission_name (as a netgame names it: the mission file's name without
// its extension) on DMDB, by the host's HOG checksum when it sent one (sha256 not all zeros),
// otherwise by name. Asks the player before downloading, then unpacks the mission into
// missions/dmdb/<id>/. Returns 1 if a mission was installed, 0 if not (the player has been told why).
// checksum: the host's level's (level_num), when it's known (a game in progress), else -1. Knowing it, the game finds
// the host's mission among several by that name by trying each.
int dmdb_fetch_mission(const char *mission_name, const ubyte *sha256, int level_num, int checksum);
#endif

#endif
