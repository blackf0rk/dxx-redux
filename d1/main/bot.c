/*
 * A computer opponent for Descent Connect (-bot [skill]), and the replay dump its numbers were measured from
 * (-bot_dump <file> with -watch_demo <recording>).
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <ctype.h>

#include "pstypes.h"
#include "args.h"
#include "timer.h"
#include "player.h"
#include "game.h"
#include "multi.h"
#include "object.h"
#include "gameseg.h"
#include "fvi.h"
#include "wall.h"
#include "switch.h"
#include "cntrlcen.h"
#include "weapon.h"
#include "laser.h"
#include "powerup.h"
#include "newdemo.h"
#include "mission.h"
#include "kconfig.h"
#include "physics.h"
#include "segment.h"
#include "bot.h"

extern int newdemo_read_frame_information(int rewrite); // newdemo.c

/* ---------- The replay dump (-bot_dump) ----------
 *
 * Every frame of a recording (watch.c's, with every object in every frame) as lines of text, for tool/botstats.py:
 *   L,<t>,<mission>,<level>                         a level starts
 *   P,<t>,<pilot>,<seg>,pos xyz,fvec xyz,rvec xyz,velocity xyz,thrust xyz,shields,energy,primary,secondary,laser level,flags,
 *     <seen>: the other pilots in its line of sight, as bits by pilot
 *   W,<t>,<signature>,<weapon id>,pos xyz,velocity xyz        a weapon in flight
 *   F,<t>,<signature>,<weapon id>,<hits a wall>,<distance>,<segment>,<side>,<wall type>,<door open>,<segment beyond>
 *                                                 a weapon first seen: the wall its line meets (its type: -1 none,
 *                                                 2 a door), and the segment on the far side
 *   U+,<t>,<signature>,<powerup id>,pos xyz       a powerup appears; U- when it goes (picked up, or gone)
 *   N,<t>,<the recording's line>                  kills and stats, as the app was sent them
 * Times are seconds into the recording.
 */
static FILE *Dump;
static double Dump_t;

int bot_dumping(void)
{
	return GameArg.BotDump != NULL;
}

void bot_dump_line(const unsigned char *data, int len)
{
	if (!Dump || len <= 0)
		return;
	while (len > 0 && (data[len - 1] == '\n' || data[len - 1] == '\r'))
		len--;
	fprintf(Dump, "N,%.3f,%.*s\n", Dump_t, len, (const char *)data);
}

#define DUMP_SIGS 65536
static int Pow_frame[DUMP_SIGS];      // the frame each powerup (by signature) was last seen in, +1
static short Pow_id[DUMP_SIGS];
static vms_vector Pow_pos[DUMP_SIGS];
static int Pow_last[MAX_OBJECTS], Pow_nlast;

static int Wep_frame[DUMP_SIGS];      // the frame each weapon was last seen in, +1

// Whether a line from an object to a point is clear of walls
static int dump_sees(object *o, const vms_vector *to)
{
	fvi_query fq;
	fvi_info hit;

	if (o->segnum < 0 || o->segnum > Highest_segment_index)
		return 0;
	fq.p0 = &o->pos;
	fq.p1 = to;
	fq.startseg = o->segnum;
	fq.rad = 0;
	fq.thisobjnum = o - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	return find_vector_intersection(&fq, &hit) == HIT_NONE;
}

// Where a weapon just fired is headed: the wall its line meets
static void dump_shot(object *o)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector dir = o->mtype.phys_info.velocity, to;
	int r, w = -1, open = 0, beyond = -1;

	if (o->segnum < 0 || o->segnum > Highest_segment_index || vm_vec_normalize_quick(&dir) == 0)
		return;
	vm_vec_scale_add(&to, &o->pos, &dir, F1_0 * 600);
	fq.p0 = &o->pos;
	fq.p1 = &to;
	fq.startseg = o->segnum;
	fq.rad = 0;
	fq.thisobjnum = o - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	r = find_vector_intersection(&fq, &hit);
	if (r == HIT_WALL && hit.hit_seg >= 0 && hit.hit_side >= 0)
	{
		int wn = Segments[hit.hit_seg].sides[hit.hit_side].wall_num;

		w = wn >= 0 ? Walls[wn].type : -1;
		open = wn >= 0 && Walls[wn].type == WALL_DOOR && Walls[wn].state != WALL_DOOR_CLOSED;
		beyond = Segments[hit.hit_seg].children[hit.hit_side];
	}
	fprintf(Dump, "F,%.3f,%d,%d,%d,%.1f,%d,%d,%d,%d,%d\n", Dump_t, o->signature, o->id, r == HIT_WALL,
		f2fl(vm_vec_dist(&hit.hit_pnt, &o->pos)), hit.hit_seg, hit.hit_side, w, open, beyond);
}

static void dump_v(const vms_vector *v)
{
	fprintf(Dump, ",%.2f,%.2f,%.2f", f2fl(v->x), f2fl(v->y), f2fl(v->z));
}

static void dump_frame(int frame)
{
	static int now[MAX_OBJECTS];
	int i, n = 0;

	for (i = 1; i <= Highest_object_index; i++)
	{
		object *o = &Objects[i];

		if (o->signature < 0)
			continue; // the replay's camera
		if (o->type == OBJ_PLAYER && o->id < MAX_PLAYERS)
		{
			player *p = &Players[o->id];
			int k, seen = 0;

			for (k = 1; k <= Highest_object_index; k++)
				if (k != i && Objects[k].type == OBJ_PLAYER && Objects[k].id < MAX_PLAYERS && Objects[k].signature >= 0 &&
				    dump_sees(o, &Objects[k].pos))
					seen |= 1 << Objects[k].id;
			fprintf(Dump, "P,%.3f,%d,%d", Dump_t, o->id, o->segnum);
			dump_v(&o->pos);
			fprintf(Dump, ",%.4f,%.4f,%.4f,%.4f,%.4f,%.4f", f2fl(o->orient.fvec.x), f2fl(o->orient.fvec.y), f2fl(o->orient.fvec.z),
				f2fl(o->orient.rvec.x), f2fl(o->orient.rvec.y), f2fl(o->orient.rvec.z));
			dump_v(&o->mtype.phys_info.velocity);
			dump_v(&o->mtype.phys_info.thrust);
			fprintf(Dump, ",%.1f,%.1f,%d,%d,%d,%u,%d\n", f2fl(p->shields), f2fl(p->energy), p->primary_weapon,
				p->secondary_weapon, p->laser_level, (unsigned)p->flags, seen);
		}
		else if (o->type == OBJ_WEAPON)
		{
			fprintf(Dump, "W,%.3f,%d,%d", Dump_t, o->signature, o->id);
			dump_v(&o->pos);
			dump_v(&o->mtype.phys_info.velocity);
			fprintf(Dump, "\n");
			if (o->signature < DUMP_SIGS)
			{
				if (Wep_frame[o->signature] != frame)
					dump_shot(o);
				Wep_frame[o->signature] = frame + 1;
			}
		}
		else if (o->type == OBJ_POWERUP && o->signature < DUMP_SIGS)
		{
			if (Pow_frame[o->signature] != frame)
			{
				fprintf(Dump, "U+,%.3f,%d,%d", Dump_t, o->signature, o->id);
				dump_v(&o->pos);
				fprintf(Dump, "\n");
			}
			Pow_frame[o->signature] = frame + 1;
			Pow_id[o->signature] = o->id;
			Pow_pos[o->signature] = o->pos;
			now[n++] = o->signature;
		}
	}
	for (i = 0; i < Pow_nlast; i++)
	{
		int s = Pow_last[i];

		if (Pow_frame[s] != frame + 1)
		{
			fprintf(Dump, "U-,%.3f,%d,%d", Dump_t, s, Pow_id[s]);
			dump_v(&Pow_pos[s]);
			fprintf(Dump, "\n");
			Pow_frame[s] = 0;
		}
	}
	memcpy(Pow_last, now, n * sizeof(now[0]));
	Pow_nlast = n;
}

void bot_dump_replay(void)
{
	int frame = 1, level = -1, reactor_gone = 0;

	Dump = fopen(GameArg.BotDump, "w");
	if (!Dump)
		exit(2);
	memset(Pow_frame, 0, sizeof(Pow_frame));
	memset(Wep_frame, 0, sizeof(Wep_frame));
	Pow_nlast = 0;
	Newdemo_vcr_state = ND_STATE_FASTFORWARD;
	for (;;)
	{
		Dump_t = f2fl(newdemo_replay_time());
		if (Current_level_num != level)
		{
			level = Current_level_num;
			fprintf(Dump, "L,%.3f,%s,%d\n", Dump_t, Current_mission ? Current_mission_filename : "", level);
		}
		if (Control_center_destroyed != reactor_gone)
		{
			reactor_gone = Control_center_destroyed;
			fprintf(Dump, "R,%.3f,%d\n", Dump_t, reactor_gone); // the reactor's destroyed (1), or no longer (0)
		}
		dump_frame(frame++);
		if (newdemo_replay_at_end() || newdemo_read_frame_information(0) == -1)
			break;
	}
	fclose(Dump);
	exit(0);
}

/* ---------- The bot (-bot [skill]) ----------
 *
 * Flies the ship as a pilot would, through the same controls (Controls), so the game sends it on like anyone's. How it
 * fights comes from good pilots' replays (d1/utilities/botstats.py: jediluke, three games on crimson and logic, an
 * hour in all), against the old autopilot's own games on Floodgate:
 *
 *   - it keeps moving: good pilots flew at a median 57 (the autopilot 22), across their nose at 38 while firing
 *     (the autopilot 17), and as much across an incoming shot's path when one was coming (33 against the autopilot's
 *     8). They didn't swerve more when shot at: they never stopped swerving. So the bot weaves all through a fight,
 *     changing which way every half second or so, and (by skill) dodges a shot it sees coming as well.
 *   - it fights from range: they fired their primaries from a median 105 (laser) to 130 (plasma and spreadfire) away,
 *     homing missiles from 86, concussions from 98, smart missiles from 134; the autopilot closed to 55. Holding
 *     that range, they were going forward on 56% of their shots and back on 43%.
 *   - it turns as a pilot turns: their median was 41 degrees a second, with a 90th percentile of 120 to 145 (the
 *     autopilot snapped round at 210); the bot's limit goes from 100 (skill 1) to 240 (skill 5), easing in and out.
 *   - it aims as they did: they fired when off the foe by a median 10 degrees, allowing for little of a moving foe's
 *     travel (a median of none, the middle half from -0.5 to 0.35 of it); the bot's aim wanders by skill, and it
 *     leads from none (skill 1) to most (skill 5).
 *   - after a respawn it goes for weapons first, as they did (quad lasers 6.5 seconds in, lasers 7.5, plasma 9,
 *     spreadfire 12, vulcan 17), then shields (taken at a median 80), then missiles (smart 51 s, homing 61),
 *     energy last.
 *   - it backs off only when nearly dead: they stopped closing below 20 shields, and kept at it above.
 *   - with nobody in sight it's always looking for them, as they are: it knows only what it's seen and heard (it can't
 *     see through walls), goes to where that was, and searches round about; with no word of anyone, it goes the
 *     rounds of the good pilots' spots (on the levels there are replays of) or places it hasn't been lately.
 */

#define BOT_PATH 300
#define BOT_SEE 300.0          // how far it looks for a foe
#define BOT_FEEL 22.0          // how far ahead it feels for walls
#define BOT_RANGE 110.0        // where it fights from (players: a median 105 to 130)
#define BOT_RANGE_SLACK 30.0
#define BOT_FUSION_RANGE 70.0  // fusion: nearer (it charges, and the bolt is slow to aim)
#define BOT_MEGA_NEAR 70.0     // a mega missile's blast: no nearer than this
#define BOT_SKIPS 8
#define DEG 57.29578

typedef struct { double x, y, z; } bv;

static bv bmk(double x, double y, double z) { bv r; r.x = x; r.y = y; r.z = z; return r; }
static bv bvv(const vms_vector *v) { return bmk(f2fl(v->x), f2fl(v->y), f2fl(v->z)); }
static vms_vector bvms(bv a) { vms_vector r; r.x = fl2f(a.x); r.y = fl2f(a.y); r.z = fl2f(a.z); return r; }
static bv badd(bv a, bv b) { return bmk(a.x + b.x, a.y + b.y, a.z + b.z); }
static bv bsub(bv a, bv b) { return bmk(a.x - b.x, a.y - b.y, a.z - b.z); }
static bv bmul(bv a, double k) { return bmk(a.x * k, a.y * k, a.z * k); }
static double bdot(bv a, bv b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static bv bcross(bv a, bv b) { return bmk(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static double blen(bv a) { return sqrt(bdot(a, a)); }
static bv bnorm(bv a) { double n = blen(a); return n > 1e-9 ? bmul(a, 1 / n) : bmk(0, 0, 0); }
static double bangle(bv a, bv b) { double c = bdot(bnorm(a), bnorm(b)); return acos(c < -1 ? -1 : c > 1 ? 1 : c) * DEG; }
static double frand(void) { return (rand() & 0x7fff) / 32768.0; }
static double grand(void) // a normal deviate
{
	double u = frand() + 1e-6, v = frand();

	return sqrt(-2 * log(u)) * cos(6.2831853 * v);
}
static double secs(fix64 t) { return (double)t / F1_0; }
static fix64 after(double s) { return timer_query() + (fix64)(s * F1_0); }

// How each skill plays. turn: the most degrees a second it turns, turn_acc how quickly it gets there; aim: how far
// its aim wanders (degrees, a deviation); cone: how far off it still fires a primary (degrees, at 100 away); lead: how
// much of a moving foe's travel it allows for; react: seconds before it acts on a foe or a shot it's just seen; dodge:
// the chance it dodges a shot coming at it; weave: how hard it swerves across the line of fire; missile: seconds
// between missiles; retreat: shields it backs off below; hear: the quietest sound it notices (of the loudest: a shot
// right by it is 1, one as far off as it carries 0), to go after whoever made it.
// door: the chance it flares a closed door on its way open before it gets there; check: flares a minute at doors it
// isn't going through (a noise to throw others off, a look at who's there); blind: the chance it fires on at where a
// foe it's lost sight of will be, and for how many seconds (blind_time). ambush: the chance it holds where a foe will
// show, or lobs a missile at where one who hasn't seen it is going, rather than going straight at them (bot_hold,
// bot_stalk).
typedef struct { double turn, turn_acc, aim, cone, lead, react, dodge, weave, missile, retreat, hear, door, check, blind, blind_time, ambush; } bot_skill;
static const bot_skill Bot_skills[5] = {
	{ 100,  350, 9.0, 14, 0.00, 0.60, 0.00, 0.55, 4.0,  0, 0.45, 0.20, 0.0, 0.10, 1.0, 0.15 },
	{ 130,  500, 6.5, 12, 0.25, 0.45, 0.30, 0.75, 3.0, 15, 0.35, 0.45, 0.5, 0.25, 1.5, 0.35 },
	{ 160,  700, 4.5, 10, 0.50, 0.32, 0.55, 0.90, 2.2, 20, 0.25, 0.70, 1.1, 0.40, 2.0, 0.55 },
	{ 200,  900, 3.0,  8, 0.70, 0.22, 0.75, 1.00, 1.6, 20, 0.15, 0.85, 1.6, 0.50, 2.5, 0.75 },
	{ 240, 1200, 1.8,  6, 0.85, 0.15, 0.90, 1.00, 1.1, 25, 0.08, 0.95, 2.2, 0.60, 3.2, 0.90 },
};

// Flares, and firing at a foe out of sight, from the same replays (botstats.py: flares, blind_fire): jediluke fired
// 8 flares a minute (watcher 4.5, the old autopilot none). Of those at closed doors, 30% (watcher 40%) were at a door
// they then flew through, from a median 38 (54) away: opening it ahead of them; the rest were at doors they didn't go
// through, from further off (90; 78), 1.1 (2.2) a minute: noise, or a look. And 40% of jediluke's shots were at a foe
// out of sight, seen in the last 5 seconds: a median 1.75 seconds after (the middle half 0.7 to 3.2); he fired so
// within 2 seconds of losing sight of one 48% of the time (watcher 30%), mostly his primary and smart missiles, aimed
// as near where they'd last been seen (22 degrees off) as where they were (21), nearer than where they'd have gone at
// the speed they were going (27): a little ahead of where they were seen.
#define BOT_DOOR_FLARE_NEAR 25.0   // a door on its way: flared from this far off at the nearest
#define BOT_DOOR_FLARE_FAR 60.0    // ... and the furthest (players: a median 38 to 54)
#define BOT_CHECK_NEAR 50.0        // a door it's passing: flared from this far off (players: a median 78 to 90)
#define BOT_CHECK_FAR 120.0
#define BOT_BLIND_LEAD 0.3         // where a foe out of sight will be: this many seconds on from where it was seen

// Hearing, as players do: the others' guns, their shots hitting walls, doors they open, their ships hitting walls or
// being hit (bot_hear: every sound the game makes, heard as loud as the game would play it to the bot's ship, through
// the mine). It goes to where it last saw or heard one, looks that way as it goes, and searches round about there.
#define BOT_CUE_GO 8.0             // seconds word of one of the others is worth going straight to
#define BOT_CUE_SEARCH 25.0        // ... and searching round about
#define BOT_CUE_LOOT 0.35          // with word of one, only powerups worth this much (bot_best_loot) first
#define BOT_LOOK 1.5               // seconds it looks toward a sound it's just heard, on its way
#define BOT_FUEL_LOW 50.0          // energy it goes to an energy centre below (and fills up to 100 there, all it gives)
#define BOT_FUEL_TOP 85.0          // passing through one: it stays a moment below this
#define BOT_FUEL_FAR 400.0         // ... if there's one within this
#define BOT_CHASE_AHEAD 1.5        // a foe it's lost sight of: it goes after where they'd be this many seconds on
#define BOT_WATCH 3.0              // ... and keeps its eyes on where they went this long

// Spots the good pilots spent their time in (their segments, the most first: botstats.py top_segments_pct), on the
// levels there are replays of; on others, it goes somewhere far it hasn't been lately
typedef struct { const char *mission; int level; short seg[8]; } bot_spots;
static const bot_spots Bot_spots[] = {
	{ "crimson", 1, { 64, 66, 8, 80, 73, 61, 70, 69 } },
	{ "logic", 1, { 65, 29, 34, 44, 63, 21, 2, 52 } },
	{ "mydeka", 1, { 87, 62, 20, 88, 0, 115, 118, 85 } },
};

enum { BG_NONE, BG_HUNT, BG_LOOT, BG_SPOT, BG_EXIT, BG_FUEL, BG_RETREAT, BG_STALK, BG_INTERCEPT };

static struct
{
	const bot_skill *k;
	int path[BOT_PATH], n, at, goal, goal_kind; // goal_kind: what the way is to (BG_)
	fix64 routed, progress, backing, dead_since;
	double best;
	int back_side;
	int loot, loot_sig;                 // the powerup it's going for
	fix64 loot_close;
	int skip[BOT_SKIPS], skip_sig[BOT_SKIPS], next_skip;
	fix64 skip_until[BOT_SKIPS];
	double turn_speed;                  // degrees a second it's turning at now
	bv aim_off, aim_to;                 // where its aim's wandered to (across the line of fire, as a slope)
	fix64 aim_next;
	int foe, foe_sig;                   // the foe in sight (object), since when, and when it was lost
	fix64 foe_since, foe_lost;
	fix64 corner_for; int corner_ammo, corner_go; // a smart missile round the corner they went behind (bot_corner_smart)
	bv weave;                           // which way it swerves, until when
	fix64 weave_until;
	int fwd;                            // in range: going in (1) or back (-1), until when
	fix64 fwd_until;
	bv dodge;
	fix64 jink_at;                      // when it may next break a foe's aim
	fix64 dodge_until;
	int shot_sig[16], shot_dodge[16], next_shot;
	fix64 missile_at, switch_at, sec_switch_at, fusion_since;
	int spot;
	fix64 seen[MAX_SEGMENTS];           // when it was last in each segment
	int last_foe, last_foe_sig;         // the foe last in sight: where, how fast, when; whether it's firing on at them
	bv last_pos, last_vel;
	int last_seg, blind;
	fix64 last_seen;
	int flared_seg[8], flared_side[8], next_flared; // doors it's flared lately, until when (not again)
	fix64 flared_until[8];
	int door_seg, door_side;            // the door it's turning to flare now (-1: none), until when it gives up
	fix64 door_until, check_at;         // check_at: when it next flares a door it's passing
	bv cue_vel;                         // which way they were going, if seen (else none)
	bv cue_pos;                         // the latest word of the others: where it saw or heard one (in cue_seg), when,
	int cue_seg, cue_who, cue_sound;    // whose (a player; -1: it can't tell), whether heard (not seen)
	fix64 cue_time;
	fix64 hunt_cue, cue_searched;       // the cue it's going to; the latest it's been to and found nobody
	bv look_pos;                        // a sound it's looking toward on its way, until when; the latest it's thought to
	fix64 look_until, look_cue;
	fix64 hold_until, hold_next;        // holding on where a foe will show (bot_hold), until when; when next it may
	fix64 ambush_calc, ambush_cue;      // where they'll show: worked out when, from which word of them
	int ambush_ok;
	bv ambush_pos;
	double ambush_way;                  // how far they've to come to get there
	fix64 approach_at;                  // when it last had word of them nearer that way than before (coming)
	fix64 stalk_next, stalk_until, stalk_calc; // lobbing at where a foe who hasn't seen it is going (bot_stalk)
	fix64 retreat_until, retreat_cool;  // falling back (bot_retreat_check)
	double hurt, last_shields;          // shields lost lately (fading over a second or two)
	int outgunned;                      // the foe's guns far outclass its own (bot_outgunned): it plays it safe
	bv icpt_pos;                        // a foe just gone: where they're heading (bot_intercept), in icpt_seg, when
	int icpt_seg;                       // they'll get there (icpt_at); till when it's at it; for which sighting
	fix64 icpt_at, icpt_until, icpt_calc, icpt_from;
	int tri[3];                         // trichording: which way it holds a key it's no use for otherwise, until when
	fix64 tri_until;
} Bot = { .foe = -1, .last_foe = -1, .door_seg = -1, .cue_seg = -1, .cue_who = -1 };

static unsigned char Bot_dying[MAX_PLAYERS]; // pilots in their death roll (bot_track_dying)
static fix64 Bot_danger[MAX_SEGMENTS];       // till when a segment's watched by a foe it's just got out of sight of

// Whether the ship can fly through: open, or a door it can open (not locked; one needing a key it has)
static int bot_passable(segment *seg, int side)
{
	int w = seg->sides[side].wall_num, k;

	if (WALL_IS_DOORWAY(seg, side) & WID_FLY_FLAG)
		return 1;
	if (w < 0 || Walls[w].type != WALL_DOOR || (Walls[w].flags & WALL_DOOR_LOCKED))
		return 0;
	k = Walls[w].keys;
	return k == KEY_NONE || (k == KEY_BLUE && (Players[Player_num].flags & PLAYER_FLAGS_BLUE_KEY)) ||
	       (k == KEY_RED && (Players[Player_num].flags & PLAYER_FLAGS_RED_KEY)) ||
	       (k == KEY_GOLD && (Players[Player_num].flags & PLAYER_FLAGS_GOLD_KEY));
}

static bv bot_seg_center(int s)
{
	vms_vector c;

	compute_segment_center(&c, &Segments[s]);
	return bvv(&c);
}

// The shortest way through the mine (by the distances between segments' centres) from one segment to another, as the
// segments after the first, into Bot.path. With no way there and nearest_ok set, the way to the nearest segment it can get
// to. Its length; -1 for none.
static double bot_route(int from, int to, int nearest_ok)
{
	static double dist[MAX_SEGMENTS];
	static short parent[MAX_SEGMENTS], back[MAX_SEGMENTS];
	static unsigned char done[MAX_SEGMENTS];
	int i, s, side, n = 0;

	Bot.n = Bot.at = 0;
	Bot.routed = Bot.progress = timer_query();
	Bot.best = 1e30;
	if (from < 0 || to < 0 || from > Highest_segment_index || to > Highest_segment_index)
		return -1;
	Bot.goal = to;
	if (from == to)
		return 0;
	for (i = 0; i <= Highest_segment_index; i++)
	{
		dist[i] = 1e30;
		parent[i] = -1;
		done[i] = 0;
	}
	dist[from] = 0;
	parent[from] = (short)from;
	for (;;)
	{
		// The nearest not done yet (a plain scan: a few hundred segments, a route a second or so)
		double bd = 1e30;
		bv c;

		s = -1;
		for (i = 0; i <= Highest_segment_index; i++)
			if (!done[i] && dist[i] < bd)
			{
				bd = dist[i];
				s = i;
			}
		if (s < 0 || s == to)
			break;
		done[s] = 1;
		c = bot_seg_center(s);
		for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
		{
			int ch = Segments[s].children[side];
			double d;

			if (!IS_CHILD(ch) || done[ch] || !bot_passable(&Segments[s], side))
				continue;
			d = blen(bsub(bot_seg_center(ch), c));
			if (Bot.seen[ch] && Bot.routed - Bot.seen[ch] < F1_0 * 15)
				d *= 1.5; // the way it's just been: another, if there's one near as short (not the same corners over and over)
			if (Bot_danger[ch] > Bot.routed)
				d *= 3; // watched (a foe it's just got out of sight of): round some other way, if there is one
			d += bd;
			if (d < dist[ch])
			{
				dist[ch] = d;
				parent[ch] = (short)s;
			}
		}
	}
	if (parent[to] < 0)
	{
		double best = 1e30;
		bv goal = bot_seg_center(to);

		if (!nearest_ok)
			return -1;
		for (i = 0; i <= Highest_segment_index; i++)
			if (parent[i] >= 0)
			{
				double d = blen(bsub(bot_seg_center(i), goal));

				if (d < best)
				{
					best = d;
					to = i;
				}
			}
		Bot.goal = to;
		if (to == from)
			return 0;
	}
	for (s = to; s != from && n < MAX_SEGMENTS; s = parent[s])
		back[n++] = (short)s;
	for (i = 0; i < n && i < BOT_PATH; i++)
		Bot.path[i] = back[n - 1 - i];
	Bot.n = i;
	return dist[to];
}

// Whether a line from the ship is clear of walls (rad 0: a line of sight; the ship's size: whether it fits); how far
// it gets, and the facing of the wall it meets (none for a door it can open: that opens as it flies into it)
static int bot_clear(object *me, bv b, fix rad, double *how_far, bv *wall)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p1 = bvms(b);
	int r;

	fq.p0 = &me->pos;
	fq.p1 = &p1;
	fq.startseg = me->segnum;
	fq.rad = rad;
	fq.thisobjnum = me - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	r = find_vector_intersection(&fq, &hit);
	if (how_far)
		*how_far = f2fl(vm_vec_dist(&hit.hit_pnt, &me->pos));
	if (wall)
	{
		*wall = bvv(&hit.hit_wallnorm);
		if (r == HIT_WALL && hit.hit_seg >= 0 && hit.hit_side >= 0 && IS_CHILD(Segments[hit.hit_seg].children[hit.hit_side]) &&
		    bot_passable(&Segments[hit.hit_seg], hit.hit_side))
			*wall = bmk(0, 0, 0);
	}
	return r == HIT_NONE;
}

// From a point (in a segment) toward another, as far as the walls let a ship go: the other, or short of the wall
static bv bot_clip(bv a, int seg, bv b)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p0 = bvms(a), p1 = bvms(b);

	if (seg < 0 || seg > Highest_segment_index || blen(bsub(b, a)) < 1)
		return b;
	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = seg;
	fq.rad = 0;
	fq.thisobjnum = -1;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	if (find_vector_intersection(&fq, &hit) == HIT_NONE)
		return b;
	return badd(a, bmul(bsub(bvv(&hit.hit_pnt), a), 0.7));
}

int bot_is_pilot_bot(int pnum)
{
	if (pnum < 0 || pnum >= MAX_PLAYERS || pnum >= N_players)
		return 0;
	if (Players[pnum].connected == CONNECT_DISCONNECTED || !Players[pnum].callsign[0])
		return 0;
	return Netgame.players[pnum].rank == 0;
}

// A pilot to fight: playing, in their ship and not in their death roll, not on the bot's team, not the host watching
static object *bot_enemy(int i)
{
	object *o;

	if (i == Player_num || (Netgame.host_is_obs && i == 0) || Players[i].connected != CONNECT_PLAYING || Players[i].objnum < 0)
		return NULL;
	if (Bot_dying[i])
		return NULL;
	if ((Game_mode & GM_TEAM) && get_team(i) == get_team(Player_num))
		return NULL;
	o = &Objects[Players[i].objnum];
	return o->type == OBJ_PLAYER ? o : NULL;
}

// Time to leave: the reactor's gone, or a pilot has reached the kill goal (which blows it, multi.c)
static int bot_leaving(void)
{
	int i;

	if (Control_center_destroyed)
		return 1;
	if (Netgame.KillGoal > 0)
		for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
			if (Players[i].KillGoalCount >= Netgame.KillGoal * 10)
				return 1;
	return 0;
}

// The level's exit: the segment and side of the wall with the exit trigger; -1 when it has none
static int bot_exit(int *side)
{
	int i;

	for (i = 0; i < Num_walls; i++)
	{
		int t = Walls[i].trigger;

		if (t >= 0 && t < Num_triggers && (Triggers[t].flags & TRIGGER_EXIT))
		{
			*side = Walls[i].sidenum;
			return Walls[i].segnum;
		}
	}
	return -1;
}

// What a powerup's worth to it now (0: nothing, it can't use it): weapons most, then shields, then missiles, energy
// last, the order good pilots took them in
static double bot_worth_base(int id);

// A good gun: anything better than the lasers it starts with (vulcan with rounds left)
static int bot_good_gun(void)
{
	player *p = &Players[Player_num];
	int pf = p->primary_weapon_flags;

	return (pf & (HAS_PLASMA_FLAG | HAS_SPREADFIRE_FLAG | HAS_FUSION_FLAG)) ||
	       ((pf & HAS_VULCAN_FLAG) && p->primary_ammo[VULCAN_INDEX] > 0) ||
	       (p->flags & PLAYER_FLAGS_QUAD_LASERS) || p->laser_level >= 2;
}

static int bot_is_gun(int id)
{
	return id == POW_QUAD_FIRE || id == POW_LASER || id == POW_PLASMA_WEAPON || id == POW_SPREADFIRE_WEAPON ||
	       id == POW_VULCAN_WEAPON || id == POW_FUSION_WEAPON;
}

// What a powerup's worth to it now. Guns are worth nearly twice as much without a good one: with only the lasers it
// starts with, a gun comes before anything but staying alive.
static double bot_worth(int id)
{
	double w = bot_worth_base(id);

	return w > 0 && bot_is_gun(id) && !bot_good_gun() ? w * 1.8 : w;
}

static double bot_worth_base(int id)
{
	// By the game's own rules (powerup.c, weapon.c): nothing for what it can't take or already has, and none for a
	// boost most of which it couldn't hold
	player *p = &Players[Player_num];
	double sh = f2fl(p->shields), en = f2fl(p->energy), boost = 3 + 3 * (NDL - Difficulty_level);
	int pf = p->primary_weapon_flags, k, vulcan = p->primary_ammo[VULCAN_INDEX], vmax = Primary_ammo_max[VULCAN_INDEX];
	// Missiles that find their own way (concussions don't count against them)
	int missiles = p->secondary_ammo[HOMING_INDEX] + p->secondary_ammo[SMART_INDEX] + p->secondary_ammo[MEGA_INDEX];
	int room[MAX_SECONDARY_WEAPONS];

	for (k = 0; k < MAX_SECONDARY_WEAPONS; k++)
		room[k] = Secondary_ammo_max[k] - p->secondary_ammo[k];
	switch (id)
	{
		case POW_QUAD_FIRE: return (p->flags & PLAYER_FLAGS_QUAD_LASERS) ? 0 : 90;
		case POW_LASER: return p->laser_level < MAX_LASER_LEVEL ? 85 : 0;
		case POW_PLASMA_WEAPON: return (pf & HAS_PLASMA_FLAG) ? 0 : 85;
		case POW_SPREADFIRE_WEAPON: return (pf & HAS_SPREADFIRE_FLAG) ? 0 : 70;
		case POW_VULCAN_WEAPON: return (pf & HAS_VULCAN_FLAG) ? (vulcan <= vmax - VULCAN_WEAPON_AMMO_AMOUNT ? 20 : 0) : 70;
		case POW_FUSION_WEAPON: return (pf & HAS_FUSION_FLAG) ? 0 : 60;
		case POW_VULCAN_AMMO: return (pf & HAS_VULCAN_FLAG) && vulcan <= vmax - VULCAN_AMMO_AMOUNT ? 20 : 0;
		case POW_SHIELD_BOOST:
			// Shields: when it needs them, before anything; when it doesn't, if they're on its way (near: worth over
			// the way there); never so near full the boost would mostly be lost
			if (200 - sh < boost)
				return 0;
			return sh < 50 ? 160 : sh < 100 ? 100 : sh < 150 ? 50 : 28;
		case POW_ENERGY:
			if (200 - en < boost)
				return 0;
			return en < 40 ? 70 : en < 100 ? 35 : 12;
		case POW_HOMING_AMMO_1: case POW_HOMING_AMMO_4: return room[HOMING_INDEX] > 0 ? (missiles < 4 ? 60 : 35) : 0;
		case POW_SMARTBOMB_WEAPON: return room[SMART_INDEX] > 0 ? (missiles < 4 ? 65 : 40) : 0;
		case POW_MEGA_WEAPON: return room[MEGA_INDEX] > 0 ? 50 : 0;
		case POW_MISSILE_1: case POW_MISSILE_4: return room[CONCUSSION_INDEX] > 0 ? (missiles + p->secondary_ammo[CONCUSSION_INDEX] < 4 ? 40 : 20) : 0;
		case POW_PROXIMITY_WEAPON: return room[PROXIMITY_INDEX] > 0 ? 8 : 0;
		case POW_CLOAK: return (p->flags & PLAYER_FLAGS_CLOAKED) ? 0 : 45;
		case POW_INVULNERABILITY: return (p->flags & PLAYER_FLAGS_INVULNERABLE) ? 0 : 70;
	}
	return 0;
}

static int bot_skipped(int objnum, int sig, fix64 now)
{
	int i;

	for (i = 0; i < BOT_SKIPS; i++)
		if (Bot.skip[i] == objnum && Bot.skip_sig[i] == sig && now < Bot.skip_until[i])
			return 1;
	return 0;
}

// The powerup best worth going for: its worth over the way there (as the crow flies); within reach, if given
static object *bot_best_loot(object *me, double within, double *worth)
{
	object *best = NULL;
	double bs = 0;
	int i;
	fix64 now = timer_query();
	bv pos = bvv(&me->pos);

	for (i = 0; i <= Highest_object_index; i++)
	{
		object *o = &Objects[i];
		double w, d, s;

		if (o->type != OBJ_POWERUP || bot_skipped(i, o->signature, now))
			continue;
		w = bot_worth(o->id);
		if (w <= 0)
			continue;
		d = blen(bsub(bvv(&o->pos), pos));
		if (within > 0 && d > within)
			continue;
		s = w / (d + 60);
		if (s > bs)
		{
			bs = s;
			best = o;
		}
	}
	if (worth)
		*worth = bs;
	return best;
}

static int bot_has(int w)
{
	int all = HAS_WEAPON_FLAG | HAS_ENERGY_FLAG | HAS_AMMO_FLAG;

	return (player_has_weapon(Player_num, w, 0) & all) == all;
}

// The primary it'd fight with at this range: the best it has ammunition or energy for
static double bot_gun_power(int w, int laser_level, int quad);

static int bot_primary(double d)
{
	player *p = &Players[Player_num];
	int w, best = LASER_INDEX, quad = (p->flags & PLAYER_FLAGS_QUAD_LASERS) != 0;
	double bs = bot_gun_power(LASER_INDEX, p->laser_level, quad);

	// The gun that does most damage (the game's weapon table), allowing for range: fusion charges and is slow to aim
	// (far off, mostly missed), spreadfire spreads (far off, most bolts miss); a vulcan with few rounds left kept
	for (w = VULCAN_INDEX; w <= FUSION_INDEX; w++)
	{
		double m;

		if (!bot_has(w) || (w == VULCAN_INDEX && p->primary_ammo[VULCAN_INDEX] < 100))
			continue;
		m = bot_gun_power(w, 0, 0);
		if (w == FUSION_INDEX && d > BOT_FUSION_RANGE * 1.5)
			m *= 0.5;
		if (w == SPREADFIRE_INDEX && d > 60)
			m *= 0.6;
		if (m > bs)
		{
			bs = m;
			best = w;
		}
	}
	return best;
}

// The missile for this range (players: homing from a median 86 away, concussion 98, smart 134); -1 for none
static int bot_secondary(double d)
{
	player *p = &Players[Player_num];

	if (p->secondary_ammo[SMART_INDEX] && d > 70)
		return SMART_INDEX;
	if (p->secondary_ammo[HOMING_INDEX] && d > 30 && d < 160)
		return HOMING_INDEX;
	if (p->secondary_ammo[MEGA_INDEX] && d > BOT_MEGA_NEAR && d < 200)
		return MEGA_INDEX;
	if (p->secondary_ammo[CONCUSSION_INDEX] && d > 25 && d < 140)
		return CONCUSSION_INDEX;
	return -1;
}

// Whether a missile still suits this range, more loosely than when choosing one (no swapping at the edge of a range)
static int bot_secondary_ok(int sec, double d)
{
	if (sec < 0 || !Players[Player_num].secondary_ammo[sec])
		return 0;
	switch (sec)
	{
		case SMART_INDEX: return d > 45;
		case HOMING_INDEX: return d > 20 && d < 200;
		case MEGA_INDEX: return d > BOT_MEGA_NEAR && d < 230;
		case CONCUSSION_INDEX: return d > 15 && d < 170;
	}
	return 0;
}

// The missile to use now (-1: none): the one selected while it suits the range, else the one for it. Swapping
// missiles makes the game wait before the next is fired (rearming), so swapping every frame, a foe at the edge of two
// ranges, it never fired one: now it swaps a second and a half apart at most.
static int bot_pick_secondary(double d, fix64 now)
{
	player *p = &Players[Player_num];
	int sec;

	if (bot_secondary_ok(p->secondary_weapon, d))
		return p->secondary_weapon;
	sec = bot_secondary(d);
	if (sec >= 0 && sec != p->secondary_weapon)
	{
		if (now < Bot.sec_switch_at)
			return -1;
		select_weapon(sec, 1, 0, 1);
		Bot.sec_switch_at = now + F1_0 * 3 / 2;
	}
	return sec;
}

// Out of shots for its guns: no energy (all but the vulcan need it) and no vulcan rounds
static int bot_starved(void)
{
	player *p = &Players[Player_num];

	return f2fl(p->energy) < 2 && !(bot_has(VULCAN_INDEX));
}

// Firepower, roughly (for whether it's outgunned): plasma and fusion 4, vulcan 2.5, spreadfire 2.2, lasers 1 to 2.2
// by level (quad: more); smart and mega missiles, and homing, count for a little
// A gun's worth in a fight: its damage a second from the game's weapon table (weapon.c, bitmaps.tbl: strength at
// this difficulty, time between shots), times the bolts a shot is (laser.c, do_laser_firing: two lasers, quads four,
// spreadfire three, plasma two, fusion two), times how much more often a faster bolt hits (vulcan rounds at 500 against
// a laser bolt's 120: the square root of the ratio). Fusion: in a multiplayer game its charge multiplier is halved
// (laser.c: a tapped bolt does half its strength, two seconds' charge its full strength), so less a second than a
// level 1 laser; but a charged hit takes off 120 at once, more than half a new ship's shields: worth half as much again
// for that. Against players, by the table (descentmissiondb.com/weapons agrees): laser 80-104 a second, quads 160-208,
// spreadfire 150, plasma 147, vulcan 80 (fast), fusion 60 tapped.
static double bot_gun_dps(int w, int laser_level, int quad)
{
	int id = Primary_weapon_to_weapon_info[w] + (w == LASER_INDEX ? laser_level : 0);
	double per = f2fl(Weapon_info[id].strength[Difficulty_level]), wait = f2fl(Weapon_info[id].fire_wait), n;
	double speed = f2fl(Weapon_info[id].speed[Difficulty_level]);

	switch (w)
	{
		case LASER_INDEX: n = quad ? 4 : 2; break;
		case SPREADFIRE_INDEX: n = 3; break;
		case PLASMA_INDEX: n = 2; break;
		case FUSION_INDEX: n = 2 * ((Game_mode & GM_MULTI) ? 0.5 : 1) * 1.5; break;
		default: n = 1; break;
	}
	return per * n / (wait > 0.01 ? wait : 0.01) * sqrt(fmax(speed, 30) / 120);
}

static double bot_gun_power(int w, int laser_level, int quad)
{
	double l1 = bot_gun_dps(LASER_INDEX, 0, 0);

	return bot_gun_dps(w, laser_level, quad) / (l1 > 0 ? l1 : 1);
}

static double bot_my_power(void)
{
	player *p = &Players[Player_num];
	double best = bot_gun_power(LASER_INDEX, p->laser_level, p->flags & PLAYER_FLAGS_QUAD_LASERS), m;
	int w;

	for (w = VULCAN_INDEX; w <= FUSION_INDEX; w++)
		if (bot_has(w) && (m = bot_gun_power(w, 0, 0)) > best)
			best = m;
	m = 0.2 * (p->secondary_ammo[SMART_INDEX] + p->secondary_ammo[MEGA_INDEX]) + 0.05 * p->secondary_ammo[HOMING_INDEX];
	return best + fmin(0.6, m); // missiles help, but run out: a laser and a few missiles is still outgunned by plasma
}

// The others' guns, as a pilot knows them: from what they've been seen firing (their shots in the mine; the game
// doesn't tell one pilot another's guns). A new life, and they're back to a laser.
static double Bot_foe_power[MAX_PLAYERS];

static void bot_track_guns(void)
{
	int i;

	for (i = 0; i <= Highest_object_index; i++)
	{
		object *o = &Objects[i], *par;
		int pn = o->ctype.laser_info.parent_num, id = o->id;
		double pw;

		if (o->type != OBJ_WEAPON || o->ctype.laser_info.parent_type != OBJ_PLAYER || pn < 0 || pn > Highest_object_index)
			continue;
		par = &Objects[pn];
		if (par->type != OBJ_PLAYER || par->signature != o->ctype.laser_info.parent_signature || par->id >= MAX_PLAYERS ||
		    par->id == Player_num)
			continue;
		if (id >= LASER_ID_L1 && id <= LASER_ID_L4)
			pw = 1 + 0.4 * (id - LASER_ID_L1);
		else if (id == VULCAN_ID)
			pw = 2.5;
		else if (id == XSPREADFIRE_ID || id == SPREADFIRE_ID)
			pw = 2.2;
		else if (id == PLASMA_ID || id == FUSION_ID)
			pw = 4;
		else
			continue; // missiles, flares: not a gun
		Bot_foe_power[par->id] = pw;
	}
	for (i = 0; i < MAX_PLAYERS; i++)
		if (Bot_dying[i] || Bot_foe_power[i] <= 0)
			Bot_foe_power[i] = 1;
}

// Outgunned by a pilot: their guns well beyond its own (a laser against plasma, say)
static int bot_outgunned(int pnum)
{
	return pnum >= 0 && pnum < MAX_PLAYERS && Bot_foe_power[pnum] >= 1.7 * bot_my_power();
}

static double bot_weapon_speed(int primary)
{
	double s = f2fl(Weapon_info[Primary_weapon_to_weapon_info[primary]].speed[Difficulty_level]);

	return s > 1 ? s : 1000;
}

// The ship's up, rolled toward the level's (world up: players fly within 30 degrees of it 80% to 95% of the time, on
// its side 1% to 3%; the bot, rolling as its turns left it, was on its side a quarter to a half of the time), no
// faster than its skill turns. Nose near straight up or down: no level to keep, the roll as it is.
static bv bot_level_up(bv nf, bv up, double dt)
{
	bv want = bsub(bmk(0, 1, 0), bmul(nf, nf.y)), u;
	double a, step, most;

	u = bnorm(bsub(up, bmul(nf, bdot(up, nf))));
	if (blen(want) < 0.35 || blen(u) < 0.5)
		return up;
	want = bnorm(want);
	a = atan2(bdot(bcross(u, want), nf), bdot(u, want));
	most = Bot.k->turn * 0.8 / DEG * dt;
	step = a > most ? most : a < -most ? -most : a;
	return bnorm(badd(bmul(u, cos(step)), bmul(bcross(nf, u), sin(step))));
}

// Turns the ship's nose toward a way, no faster than its skill turns, easing in and out as a pilot's hand does
static void bot_turn(object *me, bv want, double dt)
{
	bv f = bvv(&me->orient.fvec), axis, nf;
	double ang, need, step;
	vms_vector v, up;

	want = bnorm(want);
	nf = f;
	if (blen(want) > 0.5)
	{
		ang = bangle(f, want);
		need = sqrt(2 * Bot.k->turn_acc * ang);
		if (need > Bot.k->turn)
			need = Bot.k->turn;
		Bot.turn_speed = Bot.turn_speed < need ? fmin(need, Bot.turn_speed + Bot.k->turn_acc * dt) : need;
		step = fmin(ang, Bot.turn_speed * dt) / DEG;
		if (step > 1e-5)
		{
			axis = bcross(f, want);
			if (blen(axis) < 1e-6)
				axis = bvv(&me->orient.uvec); // right behind: round one way
			axis = bnorm(axis);
			nf = bnorm(badd(bmul(f, cos(step)), bmul(bcross(axis, f), sin(step))));
		}
	}
	v = bvms(nf);
	up = bvms(bot_level_up(nf, bvv(&me->orient.uvec), dt));
	vm_vector_2_matrix(&me->orient, &v, &up, NULL);
	me->mtype.phys_info.rotvel = vmd_zero_vector;
}

// A way across a line (any, at random)
static bv bot_across(bv line)
{
	bv r = bnorm(bmk(grand(), grand(), grand()));

	r = bsub(r, bmul(line, bdot(r, line)));
	if (blen(r) < 0.1)
		r = bcross(line, bmk(0, 1, 0));
	return bnorm(r);
}

// A shot coming its way that it's seen: which way to dodge (none: zero)
static bv bot_threat(object *me, fix64 now, double *when)
{
	bv pos = bvv(&me->pos), out = bmk(0, 0, 0), mv = bvv(&me->mtype.phys_info.velocity);
	double soonest = 1e30;
	int i, k;

	for (i = 0; i <= Highest_object_index; i++)
	{
		object *w = &Objects[i];
		bv wv, rel, dir, miss;
		double sp, along, t;
		int dodge = -1;

		if (w->type != OBJ_WEAPON || w->ctype.laser_info.parent_num == me - Objects)
			continue; // anyone's shot but its own: the others', and the reactor's
		if (w->id == FLARE_ID || w->id == PROXIMITY_ID)
			continue;
		if (secs(now - w->ctype.laser_info.creation_time) < Bot.k->react * 0.6)
			continue; // not seen yet
		// Its way relative to the ship's own (the ship moving on, a shot it's in the way of now may miss, and one off
		// to the side may not)
		wv = bsub(bvv(&w->mtype.phys_info.velocity), mv);
		sp = blen(wv);
		if (sp < 5)
			continue;
		dir = bmul(wv, 1 / sp);
		rel = bsub(pos, bvv(&w->pos));
		along = bdot(rel, dir);
		if (along < 0 || along > sp * 1.0)
			continue;
		miss = bsub(rel, bmul(dir, along));
		if (blen(miss) > f2fl(me->size) + f2fl(w->size) + 4)
			continue;
		t = along / sp;
		if (t >= soonest)
			continue;
		// Whether it dodges this one: decided once a shot, by its skill
		for (k = 0; k < 16; k++)
			if (Bot.shot_sig[k] == w->signature)
				dodge = Bot.shot_dodge[k];
		if (dodge < 0)
		{
			dodge = frand() < Bot.k->dodge;
			Bot.shot_sig[Bot.next_shot] = w->signature;
			Bot.shot_dodge[Bot.next_shot] = dodge;
			Bot.next_shot = (Bot.next_shot + 1) & 15;
		}
		if (!dodge)
			continue;
		soonest = t;
		// Out of its way across it: on the way the ship's already going across it, if it is (turning a moving ship
		// round takes a while), else away from where it'd hit
		{
			bv drift = bsub(mv, bmul(dir, bdot(mv, dir)));

			out = blen(drift) > 8 ? bnorm(drift) : blen(miss) > 0.5 ? bnorm(miss) : bot_across(dir);
		}
	}
	*when = soonest;
	return out;
}

static const bot_spots *bot_level_spots(void)
{
	int i;

	if (!Current_mission)
		return NULL;
	for (i = 0; i < (int)(sizeof(Bot_spots) / sizeof(Bot_spots[0])); i++)
		if (!d_stricmp(Bot_spots[i].mission, Current_mission_filename) && Bot_spots[i].level == Current_level_num)
			return &Bot_spots[i];
	return NULL;
}

// Somewhere far it hasn't been lately: of a few segments picked at random (a minute ago counts as never)
static int bot_far_segment(bv pos)
{
	int i, best = -1;
	double far_off = -1;
	fix64 now = timer_query();

	for (i = 0; i < 16; i++)
	{
		int s = rand() % (Highest_segment_index + 1);
		double d, age;

		age = Bot.seen[s] && now > Bot.seen[s] ? fmin(secs(now - Bot.seen[s]), 60) / 60 : 1;
		d = blen(bsub(bot_seg_center(s), pos)) * (0.25 + age);
		if (d > far_off)
		{
			far_off = d;
			best = s;
		}
	}
	return best;
}

// Round about where it last had word of one of the others: a segment near there it hasn't looked in lately
static int bot_search_segment(bv around, bv heading, bv pos)
{
	int i, best = -1;
	double score = -1;
	fix64 now = timer_query();

	for (i = 0; i < 48; i++)
	{
		int s = rand() % (Highest_segment_index + 1);
		bv c = bot_seg_center(s);
		double d = blen(bsub(c, around)), age, sc;

		if (d > 160 || blen(bsub(c, pos)) < 30)
			continue;
		age = Bot.seen[s] && now > Bot.seen[s] ? fmin(secs(now - Bot.seen[s]), 30) / 30 : 1;
		sc = age * (1 - d / 200);
		if (blen(heading) > 5 && d > 1)
			sc *= 1.5 + bdot(bnorm(heading), bnorm(bsub(c, around))); // the way they were going: 2.5 times the way back
		if (sc > score)
		{
			score = sc;
			best = s;
		}
	}
	return best;
}

// Where a foe it's lost sight of will be: on from where it saw them, at the speed they were going, through the mine
// (until the way they were going meets a wall)
static double Bot_pred_cut; // of the last bot_predict: seconds of it cut short by a wall (they'd have turned: a guess)

static int bot_predict(bv from, int seg, bv vel, double ahead, bv *at)
{
	int i, n = (int)(ahead / 0.25);
	bv p = from;

	*at = from;
	Bot_pred_cut = 0;
	for (i = 0; i < n; i++)
	{
		bv q = badd(p, bmul(vel, 0.25));
		vms_vector v = bvms(q);
		int s = find_point_seg(&v, seg);

		if (s < 0)
		{
			Bot_pred_cut = (n - i) * 0.25;
			break;
		}
		p = q;
		seg = s;
		*at = p;
	}
	return seg;
}

static int bot_is_fuelcen(int s)
{
	return s >= 0 && s <= Highest_segment_index && Segments[s].special == SEGMENT_IS_FUELCEN;
}

// Energy: low on it, to the nearest energy centre (as players keep their energy up), and there until it's full (it
// stops a moment in one it's passing through, too). 1: in one, filling up (where to hover); -1: on its way (the way's
// in Bot.path); 0: no need, or none near.
static int bot_fuel(object *me, bv *aim, double *throttle)
{
	double en = f2fl(Players[Player_num].energy), bd = 1e30;
	bv pos = bvv(&me->pos);
	int i, best = -1;

	if (bot_is_fuelcen(me->segnum) && en < (Bot.goal_kind == BG_FUEL ? 99 : BOT_FUEL_TOP))
	{
		*aim = bot_seg_center(me->segnum);
		*throttle = 0.25;
		Bot.goal_kind = BG_FUEL;
		Bot.n = Bot.at = 0;
		return 1;
	}
	if (en >= 99 || (Bot.goal_kind != BG_FUEL && en >= BOT_FUEL_LOW))
	{
		if (Bot.goal_kind == BG_FUEL)
			Bot.goal_kind = BG_NONE;
		return 0;
	}
	if (Bot.goal_kind == BG_FUEL && Bot.at < Bot.n)
		return -1;
	for (i = 0; i <= Highest_segment_index; i++)
		if (bot_is_fuelcen(i))
		{
			double d = blen(bsub(bot_seg_center(i), pos));

			if (d < bd)
			{
				bd = d;
				best = i;
			}
		}
	if (best < 0 || bd > BOT_FUEL_FAR || bot_route(me->segnum, best, 0) < 0)
	{
		if (Bot.goal_kind == BG_FUEL)
			Bot.goal_kind = BG_NONE;
		return 0;
	}
	Bot.goal_kind = BG_FUEL;
	return -1;
}

// Word of one of the others (seen or heard) new enough to go straight to, and not yet been to
static int bot_cue_fresh(fix64 now)
{
	return Bot.cue_seg >= 0 && Bot.cue_time && secs(now - Bot.cue_time) < BOT_CUE_GO && Bot.cue_time > Bot.cue_searched;
}

// Ready to go after a foe rather than powerups first: shields and energy up, and a good gun
static int bot_armed(void)
{
	player *p = &Players[Player_num];

	return f2fl(p->shields) >= 80 && f2fl(p->energy) >= 80 && bot_good_gun();
}

// Along its way: the point to make for (cutting corners where the ship fits). 0 when it's at the end, or getting
// nowhere (then it backs out a moment).
static int bot_follow(object *me, bv *aim, fix64 now)
{
	bv pos = bvv(&me->pos);
	double d;

	if (Bot.at < Bot.n - 1 && bot_clear(me, bot_seg_center(Bot.path[Bot.at + 1]), me->size, NULL, NULL))
	{
		Bot.at++;
		Bot.best = 1e30;
	}
	if (Bot.at >= Bot.n)
		return 0;
	*aim = bot_seg_center(Bot.path[Bot.at]);
	d = blen(bsub(*aim, pos));
	if (d < 10)
	{
		Bot.at++;
		Bot.best = 1e30;
		if (Bot.at >= Bot.n)
			return 0;
		*aim = bot_seg_center(Bot.path[Bot.at]);
		d = blen(bsub(*aim, pos));
	}
	if (d < Bot.best - 3)
	{
		Bot.best = d;
		Bot.progress = now;
	}
	else if (now - Bot.progress > F1_0 * 2)
	{
		Bot.backing = now + F1_0 / 2;
		Bot.back_side = (rand() & 1) ? 1 : -1;
		Bot.n = Bot.at = 0;
		Bot.goal_kind = BG_NONE;
		return 0;
	}
	return 1;
}

// Trichording, as good pilots do in a fight: all three pairs of keys held at once (on, across, up or down), the ship
// half as fast again as on one (Descent adds them up), sliding along the diagonal of its own axes nearest the way it
// wants to go. Nothing outruns a plasma bolt backing straight off; across it, fast, it misses. A way it's no use for
// (on, mostly, the nose on the foe): held one way or the other, changed now and then (hard to read).
static bv bot_trichord(object *me, bv move, fix64 now)
{
	bv ax[3];
	double c[3], m = 0;
	int k;

	ax[0] = bvv(&me->orient.fvec);
	ax[1] = bvv(&me->orient.rvec);
	ax[2] = bvv(&me->orient.uvec);
	if (now >= Bot.tri_until)
	{
		for (k = 0; k < 3; k++)
			Bot.tri[k] = frand() < 0.5 ? 1 : -1;
		Bot.tri_until = after(0.7 + frand() * 0.8);
	}
	for (k = 0; k < 3; k++)
	{
		c[k] = bdot(move, ax[k]);
		m = fmax(m, fabs(c[k]));
	}
	if (m < 1e-3)
		return move;
	move = bmk(0, 0, 0);
	for (k = 0; k < 3; k++)
		move = badd(move, bmul(ax[k], fabs(c[k]) < 0.35 * m ? Bot.tri[k] : c[k] > 0 ? 1 : -1));
	return bnorm(move);
}

// Thrust that way, full (as a pilot holds the keys down), in the ship's own terms: forward, across and up. Whichever
// way the nose is: it slides sideways as it comes round, as a pilot does.
static void bot_thrust(object *me, bv way, double throttle)
{
	bv f = bvv(&me->orient.fvec), r = bvv(&me->orient.rvec), u = bvv(&me->orient.uvec);
	double a = bdot(way, f), b = bdot(way, r), c = bdot(way, u), m = fmax(fabs(a), fmax(fabs(b), fabs(c)));
	double ft = f2fl(FrameTime);

	if (m < 1e-3)
		return;
	throttle /= m;
	Controls.forward_thrust_time = fl2f(ft * a * throttle);
	Controls.sideways_thrust_time = fl2f(ft * b * throttle);
	Controls.vertical_thrust_time = fl2f(ft * c * throttle);
}

/* ---------- Tactics: where it's good or bad to be ----------
 *
 * How good pilots play, as a long-time player put it (and the bot did none of it):
 *   - tight passages (a 20 by 20 corridor, any squeeze) are where nobody can dodge fast enough: crossed quickly,
 *     never fought in, never held;
 *   - good pilots spend most of their time firing at where they think the other will be: where they'll come into
 *     view, before they do, a missile timed to get there with them; not waiting till they see them;
 *   - one who hasn't seen you: you don't rush them; you work out where they're going, get where you can put a
 *     missile on it (out of their sight), and lob it there;
 *   - under heavy fire, or caught somewhere bad, you fall back somewhere better and fight from there;
 *   - and not the same corners and doors over and over (bot_route: the way it's just been costs more).
 */

#define BOT_TIGHT 25.0         // room to dodge (bot_map_level) under which a place is a tight passage: a 20 by 20
                               // corridor reads 20 at any angle; a room 20 high but wider, 28 (20 times root 2)
#define BOT_FOE_SPEED 45.0     // how fast it reckons a foe it can't see comes on (players: a median 57; bots 38)
#define BOT_HURT 30.0          // shields lost in a couple of seconds that's heavy fire: it falls back
#define BOT_LOW 35.0           // shields it falls back below, a foe in sight
#define BOT_RETREAT_FAR 220.0  // how far it looks for somewhere better to fall back to
#define BOT_SPOT_FAR 100.0     // how far it goes to get a missile onto where an unwary foe is going
#define BOT_SEES 65.0          // a pilot sees what's within this many degrees of their nose (near enough)

static float Bot_room[MAX_SEGMENTS];   // room to dodge round each segment's middle
static int Bot_room_level = -1, Bot_room_n = -1;

// A line of sight from a point (in a segment) to another
static int bot_los(bv a, int aseg, bv b)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p0 = bvms(a), p1 = bvms(b);

	if (aseg < 0 || aseg > Highest_segment_index)
		return 0;
	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = aseg;
	fq.rad = 0;
	fq.thisobjnum = ConsoleObject ? ConsoleObject - Objects : -1;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	return find_vector_intersection(&fq, &hit) == HIT_NONE;
}

// How far from a point the walls are, one way (up to 200)
static double bot_ray(bv c, int seg, bv d)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p0 = bvms(c), p1 = bvms(badd(c, bmul(d, 200)));

	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = seg;
	fq.rad = 0;
	fq.thisobjnum = ConsoleObject ? ConsoleObject - Objects : -1;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	find_vector_intersection(&fq, &hit);
	return f2fl(vm_vec_dist(&hit.hit_pnt, &p0));
}

// The level's map, once a level: how much room there is to dodge round each segment's middle. From the middle, lines
// out to the walls both ways along 13 directions; the narrowest way across but one: a corridor is narrow two ways
// (across and up), a low wide room only one.
static void bot_map_level(void)
{
	static const double dirs[13][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 1, 1, 0 }, { 1, -1, 0 }, { 1, 0, 1 },
		{ 1, 0, -1 }, { 0, 1, 1 }, { 0, 1, -1 }, { 1, 1, 1 }, { 1, 1, -1 }, { 1, -1, 1 }, { -1, 1, 1 } };
	const char *log = getenv("BOT_LOG");
	FILE *f = NULL;
	int s, k, i, j;

	if (Bot_room_level == Current_level_num && Bot_room_n == Highest_segment_index)
		return;
	Bot_room_level = Current_level_num;
	Bot_room_n = Highest_segment_index;
	if (log && *log)
	{
		char name[512];

		snprintf(name, sizeof(name), "%s.rooms", log);
		f = fopen(name, "w");
	}
	for (s = 0; s <= Highest_segment_index; s++)
	{
		bv c = bot_seg_center(s);
		double span[13], t;

		for (k = 0; k < 13; k++)
		{
			bv d = bnorm(bmk(dirs[k][0], dirs[k][1], dirs[k][2]));

			span[k] = bot_ray(c, s, d) + bot_ray(c, s, bmul(d, -1));
		}
		for (i = 1; i < 13; i++)
			for (j = i; j > 0 && span[j] < span[j - 1]; j--)
			{
				t = span[j];
				span[j] = span[j - 1];
				span[j - 1] = t;
			}
		Bot_room[s] = (float)span[1];
		if (f)
			fprintf(f, "%d %.1f\n", s, span[1]);
	}
	if (f)
		fclose(f);
}

static int bot_tight(int s)
{
	return s >= 0 && s <= Highest_segment_index && Bot_room[s] < BOT_TIGHT;
}

// The shortest ways out from a segment to every other (lengths, and the segment each is reached from)
static void bot_flood(int from, double *dist, short *parent)
{
	static unsigned char done[MAX_SEGMENTS];
	int i, s, side;

	for (i = 0; i <= Highest_segment_index; i++)
	{
		dist[i] = 1e30;
		parent[i] = -1;
		done[i] = 0;
	}
	if (from < 0 || from > Highest_segment_index)
		return;
	dist[from] = 0;
	parent[from] = (short)from;
	for (;;)
	{
		double bd = 1e30;
		bv c;

		s = -1;
		for (i = 0; i <= Highest_segment_index; i++)
			if (!done[i] && dist[i] < bd)
			{
				bd = dist[i];
				s = i;
			}
		if (s < 0)
			break;
		done[s] = 1;
		c = bot_seg_center(s);
		for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
		{
			int ch = Segments[s].children[side];
			double d;

			if (!IS_CHILD(ch) || done[ch] || !bot_passable(&Segments[s], side))
				continue;
			d = bd + blen(bsub(bot_seg_center(ch), c));
			if (d < dist[ch])
			{
				dist[ch] = d;
				parent[ch] = (short)s;
			}
		}
	}
}

static double bot_missile_speed(int sec)
{
	double s = f2fl(Weapon_info[Secondary_weapon_to_weapon_info[sec]].speed[Difficulty_level]);

	return s > 1 ? s : 100;
}

// Its gun for a range, chosen as in a fight (no swapping back and forth: a second between)
static void bot_ready_gun(double d, fix64 now)
{
	int prim = bot_primary(d);

	if (prim != Players[Player_num].primary_weapon && now >= Bot.switch_at)
	{
		select_weapon(prim, 0, 0, 1);
		Bot.switch_at = now + F1_0;
	}
}

// Firing at a place (not a ship): its gun when lined up, if gun_ok; a missile when lined up, if missile_ok
// Whether a missile fired now gets most of the way to a target this far off before a wall: its line of fire (the
// way it's facing) open for 85% of that (a smart missile into the floor by it is six blobs wasted, or its own end)
static int bot_missile_line(object *me, double d)
{
	bv pos = bvv(&me->pos);

	return bot_clear(me, badd(pos, bmul(bvv(&me->orient.fvec), d * 0.85)), 0, NULL, NULL);
}

static void bot_fire_at(bv at, int gun_ok, int missile_ok, fix64 now)
{
	player *pl = &Players[Player_num];
	object *me = ConsoleObject;
	bv pos = bvv(&me->pos);
	double d = blen(bsub(at, pos)), off = bangle(bvv(&me->orient.fvec), bsub(at, pos));
	int sec;

	bot_ready_gun(d, now);
	if (gun_ok && pl->primary_weapon != FUSION_INDEX && off < Bot.k->cone * 1.5)
		Controls.fire_primary_state = 1;
	sec = bot_pick_secondary(d, now);
	if (missile_ok && sec >= 0 && pl->secondary_weapon == sec && now >= Bot.missile_at && pl->secondary_ammo[sec] > 0 &&
	    off < (sec == HOMING_INDEX || sec == SMART_INDEX ? 15 : 5) && bot_missile_line(me, d))
	{
		Controls.fire_secondary_state = 1;
		Bot.missile_at = after(Bot.k->missile * (0.6 + frand() * 0.8));
	}
}

// Where a foe out of sight will come into view: on their likely way here (the shortest, from where it last saw or
// heard them), the first place it can see from where it is; and how far they've to go to get there. 0: nowhere.
static int bot_emergence(object *me, int from, bv *at, double *their_way)
{
	static double dist[MAX_SEGMENTS];
	static short parent[MAX_SEGMENTS];
	short chain[BOT_PATH];
	int n = 0, s, i;

	if (from < 0 || from > Highest_segment_index || me->segnum < 0)
		return 0;
	bot_flood(from, dist, parent);
	if (parent[me->segnum] < 0)
		return 0;
	for (s = me->segnum; n < BOT_PATH; s = parent[s])
	{
		chain[n++] = (short)s;
		if (s == from)
			break;
	}
	if (chain[n - 1] != from)
		return 0;
	for (i = n - 1; i >= 0; i--)
	{
		bv c = bot_seg_center(chain[i]);

		if (bot_clear(me, c, 0, NULL, NULL))
		{
			*at = c;
			*their_way = dist[chain[i]];
			return 1;
		}
	}
	return 0;
}

// No foe in sight, word of one lately: it holds where they'll come into view (somewhere it can dodge, not right on
// top of it), firing there as they'll get there: its gun a moment before, a missile timed to meet them. A few
// seconds; then it goes looking (and holds again later). By its skill, how often it holds rather than chases.
// 1: holding (nose, move set; fires).
static int bot_hold(object *me, bv *nose, bv *move, fix64 now)
{
	player *pl = &Players[Player_num];
	bv pos = bvv(&me->pos), to;
	double age, d, eta, flight;
	int sec;

	if (!Bot.cue_time || Bot.cue_who < 0 || Bot.cue_seg < 0 || bot_tight(me->segnum))
	{
		Bot.hold_until = 0;
		return 0;
	}
	age = secs(now - Bot.cue_time);
	if (age > 6)
	{
		Bot.hold_until = 0;
		return 0;
	}
	if (now >= Bot.hold_until)
	{
		if (Bot.hold_until)
		{
			Bot.hold_until = 0;
			Bot.hold_next = after(3 + frand() * 3); // held long enough: go and look
			return 0;
		}
		if (now < Bot.hold_next)
			return 0;
		Bot.hold_next = after(2);
		if (!Bot.outgunned && frand() >= Bot.k->ambush)
			return 0; // outgunned: it lies in wait, always, rather than go after them
		Bot.hold_until = after(2.5 + frand() * 3);
		Bot.ambush_calc = 0;
		Bot.ambush_ok = 0;
		Bot.approach_at = 0;
	}
	// Where they'll show, worked out anew now and then (and as soon as there's new word of them). Word of them
	// nearer than before, on their way here: they're coming.
	if (now >= Bot.ambush_calc || Bot.ambush_cue != Bot.cue_time)
	{
		int fresh = Bot.ambush_cue != Bot.cue_time;
		double was = Bot.ambush_ok ? Bot.ambush_way : 1e30;

		Bot.ambush_calc = now + F1_0 * 2 / 5;
		Bot.ambush_cue = Bot.cue_time;
		Bot.ambush_ok = bot_emergence(me, Bot.cue_seg, &Bot.ambush_pos, &Bot.ambush_way);
		if (fresh && Bot.ambush_ok && Bot.ambush_way < was - 10)
			Bot.approach_at = now;
	}
	to = bsub(Bot.ambush_pos, pos);
	d = blen(to);
	if (!Bot.ambush_ok || d < 25)
	{
		Bot.hold_until = 0;
		Bot.hold_next = after(3);
		return 0; // nowhere to hold on, or right on top of it: off looking
	}
	eta = Bot.ambush_way / BOT_FOE_SPEED - age;
	*nose = bnorm(to);
	// Moving across while it waits (not a sitting target), back a little if it's close, on a little if it's far
	if (now >= Bot.weave_until || fabs(bdot(Bot.weave, *nose)) > 0.5)
	{
		Bot.weave = bot_across(*nose);
		Bot.weave_until = after(0.6 + frand() * 0.8);
	}
	*move = bmul(Bot.weave, 0.8);
	if (d < 60)
		*move = badd(*move, bmul(*nose, -0.7));
	else if (d > 200)
		*move = badd(*move, bmul(*nose, 0.5));
	flight = d / bot_weapon_speed(pl->primary_weapon);
	sec = bot_pick_secondary(d, now); // its missile for the range picked, ready
	// No firing on a guess at where they'll show (most such shots, even timed on word of them, hit nothing: runs J-L,
	// 60-80%): its nose on the place, its gun ready, it fires once they're in sight
	(void)eta; (void)flight; (void)sec;
	bot_ready_gun(d, now);
	return 1;
}

// A place, near, out of the foe's sight, with a line onto a point (where it'll lob a missile at them from); -1: none
static int bot_firing_spot(object *me, object *foe, bv at)
{
	static double dist[MAX_SEGMENTS];
	static short parent[MAX_SEGMENTS];
	bv fp = bvv(&foe->pos);
	double best = 1e30;
	int s, pick = -1;

	bot_flood(me->segnum, dist, parent);
	for (s = 0; s <= Highest_segment_index; s++)
	{
		bv c;

		if (dist[s] > BOT_SPOT_FAR || dist[s] >= best || bot_tight(s))
			continue;
		c = bot_seg_center(s);
		if (blen(bsub(c, fp)) < 50 || !bot_los(c, s, at) || bot_los(fp, foe->segnum, c))
			continue;
		best = dist[s];
		pick = s;
	}
	return pick;
}

static int bot_alive(object *o);

// Where a pilot going that way will be in a while: through the mine as pilots fly it, along the corridors (at each
// segment, on through the opening nearest the way they're going, never back), at the speed they're going (or 30, at
// least). The segment; -1 for none.
static int bot_corridor_predict(int seg, bv from, bv vel, double ahead, bv *at)
{
	double left = fmax(blen(vel), 30) * ahead;
	bv head = bnorm(vel), p = from;
	int cur = seg, prev = -1, steps;

	*at = from;
	if (seg < 0 || seg > Highest_segment_index)
		return -1;
	if (blen(head) < 0.5)
		return seg; // still: where they are
	for (steps = 0; steps < 40; steps++)
	{
		bv c = bot_seg_center(cur);
		double bd = 0.2, step;
		int side, next = -1;
		bv to;

		for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
		{
			int ch = Segments[cur].children[side];
			double dd;

			if (!IS_CHILD(ch) || ch == prev || !bot_passable(&Segments[cur], side))
				continue;
			dd = bdot(bnorm(bsub(bot_seg_center(ch), c)), head);
			if (dd > bd)
			{
				bd = dd;
				next = ch;
			}
		}
		if (next < 0)
			break; // a dead end: there
		to = bsub(bot_seg_center(next), p);
		step = blen(to);
		if (step >= left)
		{
			*at = badd(p, bmul(bnorm(to), left));
			return step > 1e-3 && left < step / 2 ? cur : next;
		}
		left -= step;
		p = bot_seg_center(next);
		head = bnorm(bsub(p, c));
		prev = cur;
		cur = next;
	}
	*at = p;
	return cur;
}

// A place near (it can get to within a time), not a tight passage, with a line onto a point not right on top of it;
// -1: none
static int bot_spot_onto(object *me, bv at, double within_secs)
{
	static double dist[MAX_SEGMENTS];
	static short parent[MAX_SEGMENTS];
	double best = 1e30, reach = fmin(BOT_SPOT_FAR, 45 * within_secs);
	int s, pick = -1;

	bot_flood(me->segnum, dist, parent);
	for (s = 0; s <= Highest_segment_index; s++)
	{
		bv c;

		if (dist[s] > reach || dist[s] >= best || bot_tight(s))
			continue;
		c = bot_seg_center(s);
		if (blen(bsub(c, at)) < 40 || !bot_los(c, s, at))
			continue;
		best = dist[s];
		pick = s;
	}
	return pick;
}

// Just out of a foe's sight: they'll do as it does. They'll watch where it went, and fire at where it was heading
// (on along the corridor). So for a few seconds those are no way back to them: every segment they can see from where
// they were, and where it was heading and round about. It comes back some other way (bot_route), or through fast.
#define BOT_DANGER_SECS 6.0
static void bot_mark_danger(object *me, bv foe_pos, int foe_seg, fix64 now)
{
	fix64 until = now + (fix64)(BOT_DANGER_SECS * F1_0);
	bv at;
	int s, side, h;

	if (foe_seg < 0 || foe_seg > Highest_segment_index)
		return;
	for (s = 0; s <= Highest_segment_index; s++)
		if (blen(bsub(bot_seg_center(s), foe_pos)) < 250 && bot_los(foe_pos, foe_seg, bot_seg_center(s)))
			Bot_danger[s] = until;
	h = bot_corridor_predict(me->segnum, bvv(&me->pos), bvv(&me->mtype.phys_info.velocity), 1.5, &at);
	if (h < 0)
		return;
	Bot_danger[h] = until;
	for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
		if (IS_CHILD(Segments[h].children[side]))
			Bot_danger[Segments[h].children[side]] = until;
}

static void bot_intercept_end(void)
{
	Bot.icpt_until = 0;
	if (Bot.goal_kind == BG_INTERCEPT)
	{
		Bot.goal_kind = BG_NONE;
		Bot.n = Bot.at = 0;
	}
}

// A foe just gone out of sight: as good pilots do, it doesn't turn its back or wander off. It works out where they're
// heading (a second or two on, along the corridors), gets where it has a line onto there (staying put if it has one),
// eyes on it, and fires there as they'll arrive: its gun from just before, a missile timed to meet them. By its skill,
// how often. 1: at it (nose, move set; fires).
static int bot_intercept(object *me, bv *nose, bv *move, fix64 now)
{
	object *o;
	bv pos = bvv(&me->pos), to, aim;
	double d, left, flight;
	int sec, s;

	if (Bot.icpt_until && now > Bot.icpt_until)
	{
		bot_intercept_end();
		return 0;
	}
	if (Bot.last_foe < 0)
	{
		bot_intercept_end();
		return 0;
	}
	o = &Objects[Bot.last_foe];
	if (o->signature != Bot.last_foe_sig || !bot_alive(o))
	{
		bot_intercept_end();
		return 0;
	}
	if (!Bot.icpt_until)
	{
		double ahead;

		// Just lost sight of them (once a sighting): whether it goes for where they're going, by its skill
		if (secs(now - Bot.last_seen) > 0.5 || Bot.icpt_from == Bot.last_seen)
			return 0;
		Bot.icpt_from = Bot.last_seen;
		if (frand() >= Bot.k->ambush)
			return 0;
		ahead = 1.5 + frand();
		Bot.icpt_seg = bot_corridor_predict(Bot.last_seg, Bot.last_pos, Bot.last_vel, ahead, &Bot.icpt_pos);
		if (Bot.icpt_seg < 0)
			return 0;
		Bot.icpt_at = Bot.last_seen + (fix64)(ahead * F1_0);
		Bot.icpt_until = Bot.icpt_at + F1_0 * 3 / 2;
		Bot.icpt_calc = 0;
		Bot.cue_pos = Bot.icpt_pos; // and that's where it'll look for them after
		Bot.cue_seg = Bot.icpt_seg;
		Bot.cue_time = now;
	}
	to = bsub(Bot.icpt_pos, pos);
	d = blen(to);
	if (d < 30)
	{
		bot_intercept_end(); // right there: it'll see them, or go on looking
		return 0;
	}
	left = secs(Bot.icpt_at - now);
	if (bot_clear(me, Bot.icpt_pos, 0, NULL, NULL))
	{
		// A line onto it: here, sliding a little, its weapons on it
		player *pl = &Players[Player_num];

		if (Bot.goal_kind == BG_INTERCEPT)
		{
			Bot.goal_kind = BG_NONE;
			Bot.n = Bot.at = 0;
		}
		*nose = bnorm(to);
		if (now >= Bot.weave_until || fabs(bdot(Bot.weave, *nose)) > 0.5)
		{
			Bot.weave = bot_across(*nose);
			Bot.weave_until = after(0.6 + frand() * 0.8);
		}
		*move = bmul(Bot.weave, 0.6);
		flight = d / bot_weapon_speed(pl->primary_weapon);
		sec = bot_pick_secondary(d, now);
		if (blen(Bot.last_vel) > 15) // they were going somewhere: else no telling where (no firing on a guess)
			bot_fire_at(Bot.icpt_pos, d < 100 && left - flight < 0.3 && left - flight > -0.3, // near: a long way off, a guess at
			                                                                                   // where they'll be is mostly wrong
				sec >= 0 && fabs(left - d / bot_missile_speed(sec)) < 0.3, now);
		return 1;
	}
	// No line onto it from here: somewhere near that has (that it can get to in time), its eyes on it on the way
	if (now >= Bot.icpt_calc)
	{
		Bot.icpt_calc = now + F1_0 / 2;
		s = bot_spot_onto(me, Bot.icpt_pos, fmax(left, 0) + 1);
		if (s < 0 || bot_route(me->segnum, s, 0) <= 0)
		{
			bot_intercept_end();
			return 0;
		}
		Bot.goal_kind = BG_INTERCEPT;
	}
	if (Bot.goal_kind == BG_INTERCEPT && Bot.n && bot_follow(me, &aim, now))
	{
		*move = bnorm(bsub(aim, pos));
		*nose = bnorm(to);
		return 1;
	}
	bot_intercept_end();
	return 0;
}

// A foe in sight who hasn't seen it (their nose well away from it): it doesn't rush them. It works out where they'll
// be when a missile gets there (on from where they are, at the speed they're going, through the mine), and lobs one
// there, and its gun, from where it is if it has a line onto it, else from somewhere near out of their sight that
// has. Till they see it, or a few seconds. By its skill, how often. 1: stalking (nose, move set; fires).
static int bot_stalk(object *me, object *foe, bv *nose, bv *move, fix64 now)
{
	player *pl = &Players[Player_num];
	bv pos = bvv(&me->pos), fp = bvv(&foe->pos), p, aim;
	double d = blen(bsub(fp, pos)), sp, t;
	int sec, s;

	sec = bot_pick_secondary(d, now);
	if (bangle(bvv(&foe->orient.fvec), bsub(pos, fp)) < BOT_SEES || d < 50 || d > 250 || bot_tight(me->segnum) || sec < 0 ||
	    !pl->secondary_ammo[sec])
	{
		if (Bot.goal_kind == BG_STALK)
		{
			Bot.goal_kind = BG_NONE;
			Bot.n = Bot.at = 0;
		}
		return 0;
	}
	if (Bot.goal_kind != BG_STALK)
	{
		if (now < Bot.stalk_next)
			return 0;
		Bot.stalk_next = after(2);
		if (frand() >= Bot.k->ambush)
			return 0;
		Bot.goal_kind = BG_STALK;
		Bot.n = Bot.at = 0;
		Bot.stalk_until = after(4);
		Bot.stalk_calc = 0;
	}
	if (now > Bot.stalk_until)
	{
		Bot.goal_kind = BG_NONE;
		Bot.n = Bot.at = 0;
		return 0;
	}
	sp = bot_missile_speed(sec);
	t = fmin(3, fmax(0.4, d / sp));
	bot_predict(fp, foe->segnum, bvv(&foe->mtype.phys_info.velocity), t, &p);
	if (Bot_pred_cut > 0.4)
	{
		// Going into a wall: they'll turn, no telling where; not a missile on a guess
		Bot.goal_kind = BG_NONE;
		Bot.n = Bot.at = 0;
		return 0;
	}
	if (bot_clear(me, p, 0, NULL, NULL))
	{
		// A line onto where they're going: there, from here, still but for a little sideways
		*nose = bnorm(bsub(p, pos));
		if (now >= Bot.weave_until || fabs(bdot(Bot.weave, *nose)) > 0.5)
		{
			Bot.weave = bot_across(*nose);
			Bot.weave_until = after(0.6 + frand() * 0.8);
		}
		*move = bmul(Bot.weave, 0.4);
		bot_fire_at(p, 0, 1, now); // not its gun: that would get there long before them, and give it away
		if (Controls.fire_secondary_state && Bot.stalk_until > after(0.7))
			Bot.stalk_until = after(0.7); // lobbed: a moment to see it go, then in after it
		Bot.n = Bot.at = 0;
		return 1;
	}
	// No line onto it from here: somewhere near, out of their sight, that has (worked out now and then)
	if (now >= Bot.stalk_calc)
	{
		Bot.stalk_calc = now + F1_0 / 2;
		s = bot_firing_spot(me, foe, p);
		if (s < 0 || bot_route(me->segnum, s, 0) < 0)
		{
			Bot.goal_kind = BG_NONE;
			Bot.n = Bot.at = 0;
			return 0;
		}
	}
	if (Bot.n && Bot.at < Bot.n && bot_follow(me, &aim, now))
	{
		*move = bnorm(bsub(aim, pos));
		*nose = bnorm(bsub(fp, pos)); // an eye on them on its way
		return 1;
	}
	Bot.goal_kind = BG_NONE;
	Bot.n = Bot.at = 0;
	return 0;
}

// Somewhere better to fall back to from a foe: near, with room to dodge, out of their sight, not toward them; -1:
// none
static int bot_pick_retreat(object *me, bv threat, int threat_seg)
{
	static double dist[MAX_SEGMENTS];
	static short parent[MAX_SEGMENTS];
	bv pos = bvv(&me->pos);
	double bs = -1e30, my_d = blen(bsub(threat, pos));
	int s, best = -1;

	bot_flood(me->segnum, dist, parent);
	for (s = 0; s <= Highest_segment_index; s++)
	{
		bv c;
		double sc;

		if (dist[s] < 30 || dist[s] > BOT_RETREAT_FAR || bot_tight(s))
			continue;
		c = bot_seg_center(s);
		sc = fmin(Bot_room[s], 90) / 90 - dist[s] / 300 + (blen(bsub(c, threat)) > my_d ? 0.4 : -0.6);
		if (sc + 1 <= bs)
			continue; // even out of their sight, no better
		if (!bot_los(threat, threat_seg, c))
			sc += 1;
		if (sc > bs)
		{
			bs = sc;
			best = s;
		}
	}
	return best;
}

// Fighting: whether to fall back (heavy fire, low shields, or a tight passage with them in it too, or near), and
// where to. By its skill, how often it has the sense to. Sets the way (BG_RETREAT).
static void bot_retreat_check(object *me, object *foe, fix64 now)
{
	double d = blen(bsub(bvv(&foe->pos), bvv(&me->pos)));
	int s;

	if (Bot.goal_kind == BG_RETREAT || now < Bot.retreat_cool)
		return;
	int outgunned = Bot.outgunned && d < 300 && bangle(bvv(&foe->orient.fvec), bsub(bvv(&me->pos), bvv(&foe->pos))) < BOT_SEES;

	if (!(outgunned || Bot.hurt > BOT_HURT || f2fl(Players[Player_num].shields) < BOT_LOW || (bot_tight(me->segnum) && d < 160)))
		return;
	Bot.retreat_cool = after(1.5);
	if (frand() >= (outgunned ? 0.6 + 0.4 * Bot.k->dodge : 0.3 + 0.7 * Bot.k->dodge))
		return;
	s = bot_pick_retreat(me, bvv(&foe->pos), foe->segnum);
	if (s < 0 || bot_route(me->segnum, s, 0) <= 0)
		return;
	Bot.goal_kind = BG_RETREAT;
	Bot.retreat_until = after(4);
}

// A powerup it wants more than a fight: a gun, without one worth having (or outgunned); else anything worth the way
static int bot_wants_loot(object *me)
{
	double worth;
	object *loot = bot_best_loot(me, 0, &worth);

	if (!loot)
		return 0;
	if ((!bot_good_gun() || Bot.outgunned) && bot_is_gun(loot->id))
		return 1;
	return worth >= BOT_CUE_LOOT || !bot_armed();
}

// Fighting a foe in sight: where to point and which way to go; fires
static void bot_fight(object *me, object *foe, bv *nose, bv *move, fix64 now, double dt)
{
	player *pl = &Players[Player_num];
	bv pos = bvv(&me->pos), f = bvv(&me->orient.fvec), fp = bvv(&foe->pos), fv = bvv(&foe->mtype.phys_info.velocity);
	bv to, aim;
	double d = blen(bsub(fp, pos)), range, flight, cone, off, worth;
	int prim, sec, reacting = now - Bot.foe_since < (fix64)(Bot.k->react * F1_0);
	object *loot;

	to = bnorm(bsub(fp, pos));

	// Its weapons for this range (no swapping back and forth: a second between)
	prim = bot_primary(d);
	if (prim != pl->primary_weapon && now >= Bot.switch_at)
	{
		select_weapon(prim, 0, 0, 1);
		Bot.switch_at = now + F1_0;
	}
	sec = bot_pick_secondary(d, now);

	// Aim: where the foe will be when a shot gets there (as much of that as its skill allows for), off by its aim's
	// wander, which drifts somewhere new every half second or so
	flight = d / bot_weapon_speed(pl->primary_weapon);
	aim = bot_clip(fp, foe->segnum, badd(fp, bmul(fv, flight * Bot.k->lead))); // not into a wall: they'll turn first
	// Leading them only through open space: a lead point it can't see (round the corner they're making for, behind a
	// pillar) puts its shots into the wall by it; half the lead, else straight at them
	if (!bot_clear(me, aim, 0, NULL, NULL))
	{
		aim = bot_clip(fp, foe->segnum, badd(fp, bmul(fv, flight * Bot.k->lead * 0.5)));
		if (!bot_clear(me, aim, 0, NULL, NULL))
			aim = fp;
	}
	if (now >= Bot.aim_next)
	{
		Bot.aim_to = bmul(bot_across(to), tan(grand() * Bot.k->aim / DEG));
		Bot.aim_next = after(0.3 + frand() * 0.5);
	}
	Bot.aim_off = badd(Bot.aim_off, bmul(bsub(Bot.aim_to, Bot.aim_off), fmin(1, dt * 4)));
	*nose = bnorm(badd(bnorm(bsub(aim, pos)), Bot.aim_off));
	if (now - Bot.foe_since < (fix64)(Bot.k->react * F1_0 / 2))
		*nose = f; // hasn't taken it in yet

	// Range: in or out to where it fights from; there, now in, now back, as they did (in 56% of the time)
	// Never closing in down a tight passage (theirs or its own: no room to dodge), into their nose lined up on it, or
	// while it's taking fire: it holds off and lets them come
	range = pl->primary_weapon == FUSION_INDEX ? BOT_FUSION_RANGE : BOT_RANGE;
	{
		int wary = Bot.outgunned || bot_tight(me->segnum) || bot_tight(foe->segnum) || Bot.hurt > BOT_HURT / 3 ||
		           bangle(bvv(&foe->orient.fvec), bsub(pos, fp)) < 10;

		if (Bot.k->retreat > 0 && f2fl(pl->shields) < Bot.k->retreat)
			*move = bmul(to, -1);
		else if (d > range + BOT_RANGE_SLACK)
			*move = wary ? bmk(0, 0, 0) : to;
		else if (d < range - BOT_RANGE_SLACK)
			*move = bmul(to, -1);
		else
		{
			if (now >= Bot.fwd_until)
			{
				Bot.fwd = frand() < (Bot.outgunned ? 0.05 : wary ? 0.2 : 0.56) ? 1 : -1;
				Bot.fwd_until = after(0.4 + frand() * 0.8);
			}
			*move = bmul(to, Bot.fwd);
		}
	}
	// Weaving across the line of fire: one way for a while (a ship takes time to get going across), then a sharp turn
	// to another (not back the way it came, mostly). And as the foe lines up on it, a new way before they fire, as
	// good pilots break aim (by its skill: the chance it dodges).
	{
		bv ff = bvv(&foe->orient.fvec);
		int aimed = bangle(ff, bsub(pos, fp)) < 6 && now >= Bot.jink_at;

		if (aimed)
			Bot.jink_at = after(0.6 + frand() * 0.6);
		if (now >= Bot.weave_until || fabs(bdot(Bot.weave, to)) > 0.5 || (aimed && frand() < Bot.k->dodge))
		{
			bv w = bot_across(to);
			int k;

			for (k = 0; k < 4 && bdot(w, Bot.weave) > 0.2; k++)
				w = bot_across(to);
			Bot.weave = w;
			Bot.weave_until = after(0.5 + frand() * 0.9);
		}
	}
	*move = badd(*move, bmul(Bot.weave, 1.6 * Bot.k->weave));

	// Fire: lined up near enough (its cone, narrower further off, never narrower than the foe's ship), once it's
	// taken the foe in. Fusion charges a moment, and lets go lined up.
	off = bangle(f, bsub(aim, pos));
	cone = fmax(Bot.k->cone * fmin(1, 100 / fmax(d, 1)), atan(f2fl(foe->size) / fmax(d, 1)) * DEG);
	if (!reacting)
	{
		if (pl->primary_weapon == FUSION_INDEX)
		{
			if (!Bot.fusion_since && off < cone * 2 && d < BOT_FUSION_RANGE * 1.5)
				Bot.fusion_since = now;
			if (Bot.fusion_since)
			{
				Controls.fire_primary_state = 1;
				if ((now - Bot.fusion_since > F1_0 * 3 / 4 && off < cone) || now - Bot.fusion_since > F1_0 * 3 / 2)
				{
					Controls.fire_primary_state = 0; // let go: it fires
					Bot.fusion_since = 0;
				}
			}
		}
		else
			Controls.fire_primary_state = off < cone;
		// A missile now and then, lined up (homing and smart missiles find their own way: less so)
		int low = f2fl(pl->shields) < BOT_LOW || Bot.hurt > BOT_HURT;
		if (sec >= 0 && pl->secondary_weapon == sec && now >= Bot.missile_at && pl->secondary_ammo[sec] > 0 &&
		    off < (sec == HOMING_INDEX || sec == SMART_INDEX ? 20 : low ? 12 : 8) && bot_missile_line(me, d))
		{
			Controls.fire_secondary_state = 1;
			Bot.missile_at = after(Bot.k->missile * (0.6 + frand() * 0.8) * (bot_starved() || low ? 0.4 : Bot.outgunned ? 0.5 : 1) *
			                       (pl->secondary_ammo[sec] >= 6 ? 0.5 : pl->secondary_ammo[sec] >= 3 ? 0.75 : 1)); // no guns, outgunned, about to die with them, or plenty: missiles
		}
	}
	else
		Bot.fusion_since = 0;

	// Something good right by it, in sight: that way a little, still fighting
	loot = bot_best_loot(me, 45, &worth);
	if (loot && worth > 0.4 && bot_clear(me, bvv(&loot->pos), 0, NULL, NULL))
		*move = badd(*move, bmul(bnorm(bsub(bvv(&loot->pos), pos)), 0.8));
}

// No foe in sight: where to go next (a powerup worth it, the nearest pilot, a good spot, the exit); 0 when there's
// nowhere (it's backing out of a corner)
static int bot_travel(object *me, object *prey, int leaving, int exit_seg, int exit_side, bv *aim, double *throttle, fix64 now)
{
	bv pos = bvv(&me->pos);
	double worth;
	object *loot;
	int fuel;

	if (leaving)
	{
		if (me->segnum == exit_seg)
		{
			// In the exit's segment: on through the exit
			vms_vector sc;

			compute_center_point_on_side(&sc, &Segments[exit_seg], exit_side);
			*aim = badd(bvv(&sc), bmul(bnorm(bsub(bvv(&sc), bot_seg_center(exit_seg))), 20));
			return 1;
		}
		if (Bot.goal_kind != BG_EXIT || Bot.at >= Bot.n)
		{
			bot_route(me->segnum, exit_seg, 1);
			Bot.goal_kind = BG_EXIT;
		}
	}
	else if ((fuel = bot_fuel(me, aim, throttle)) != 0)
	{
		if (fuel > 0)
			return 1; // in an energy centre, filling up; else on its way to one
	}
	else
	{
		// Something worth having: the powerup best worth the way there
		loot = bot_best_loot(me, 0, &worth);
		if (loot && worth < BOT_CUE_LOOT && bot_cue_fresh(now) && bot_armed() && !Bot.outgunned)
		{
			loot = NULL; // word of one of the others: after them, unless it's something it badly needs
			if (Bot.goal_kind == BG_LOOT)
				Bot.goal_kind = BG_NONE;
		}
		if (loot && (Bot.goal_kind != BG_LOOT || Bot.loot != loot - Objects || Bot.loot_sig != loot->signature))
		{
			Bot.loot = loot - Objects;
			Bot.loot_sig = loot->signature;
			Bot.loot_close = 0;
			if (bot_route(me->segnum, loot->segnum, 0) >= 0)
				Bot.goal_kind = BG_LOOT;
		}
		if (Bot.goal_kind == BG_LOOT)
		{
			object *o = &Objects[Bot.loot];

			if (o->type != OBJ_POWERUP || o->signature != Bot.loot_sig)
				Bot.goal_kind = BG_NONE; // taken
			else
			{
				// At it a second and it's still there: it can't use it (full up), passed over a while
				if (blen(bsub(bvv(&o->pos), pos)) < 12)
				{
					if (!Bot.loot_close)
						Bot.loot_close = now;
					else if (now - Bot.loot_close > F1_0)
					{
						Bot.skip[Bot.next_skip] = Bot.loot;
						Bot.skip_sig[Bot.next_skip] = Bot.loot_sig;
						Bot.skip_until[Bot.next_skip] = now + F1_0 * 30;
						Bot.next_skip = (Bot.next_skip + 1) % BOT_SKIPS;
						Bot.goal_kind = BG_NONE;
					}
				}
				// In sight, and the ship fits straight there: straight there
				if (Bot.goal_kind == BG_LOOT && bot_clear(me, bvv(&o->pos), me->size, NULL, NULL))
				{
					*aim = bvv(&o->pos);
					return 1;
				}
			}
		}
		// Nothing to fetch: always after the others. Straight to where it last saw or heard one (anew when it hears of
		// somewhere else); there, and nobody: round about there, where it's not looked lately, as they'll have moved
		// on; no word of anyone for a while: the good pilots' spots (somewhere far, on a level without them)
		if (Bot.goal_kind == BG_HUNT && Bot.at >= Bot.n)
			Bot.cue_searched = Bot.hunt_cue;
		if (Bot.outgunned && Bot.goal_kind == BG_HUNT)
		{
			Bot.goal_kind = BG_NONE; // outgunned: not after them (it waits for them, or gets a gun)
			Bot.n = Bot.at = 0;
		}
		if (bot_cue_fresh(now) && !Bot.outgunned && (Bot.goal_kind != BG_HUNT || (Bot.cue_seg != Bot.goal && now - Bot.routed > F1_0 / 2)))
		{
			if (bot_route(me->segnum, Bot.cue_seg, 1) >= 0)
			{
				Bot.goal_kind = BG_HUNT;
				Bot.hunt_cue = Bot.cue_time;
			}
		}
		else if (Bot.goal_kind == BG_HUNT && Bot.cue_seg == Bot.goal)
			Bot.hunt_cue = Bot.cue_time; // more from where it's going
		else if (Bot.goal_kind == BG_NONE || Bot.at >= Bot.n)
		{
			int to = -1;

			if (Bot.cue_time && !Bot.outgunned && secs(now - Bot.cue_time) < BOT_CUE_SEARCH)
				to = bot_search_segment(Bot.cue_pos, Bot.cue_vel, pos);
			if (to < 0)
			{
				const bot_spots *sp = bot_level_spots();

				if (sp)
				{
					Bot.spot = (Bot.spot + 1 + rand() % 3) % 8;
					to = sp->seg[Bot.spot];
				}
				if (to < 0 || to > Highest_segment_index)
					to = bot_far_segment(pos);
			}
			bot_route(me->segnum, to, 1);
			Bot.goal_kind = BG_SPOT;
		}
	}
	if (!Bot.n || !bot_follow(me, aim, now))
	{
		if (Bot.backing)
			return 0;
		if (Bot.goal_kind == BG_HUNT)
			Bot.cue_searched = Bot.hunt_cue; // where it heard them, and nobody
		Bot.goal_kind = BG_NONE; // there: somewhere new next frame
		*aim = badd(pos, bmul(bvv(&me->orient.fvec), 30));
		*throttle = 0.3;
		return 1;
	}
	// Slower into a sharp turn just ahead (not in a tight passage: through those flat out)
	if (Bot.at + 1 < Bot.n && blen(bsub(*aim, pos)) < 30 && !bot_tight(me->segnum) && Bot_danger[me->segnum] <= now &&
	    bdot(bnorm(bsub(*aim, pos)), bnorm(bsub(bot_seg_center(Bot.path[Bot.at + 1]), *aim))) < 0.3)
		*throttle = 0.6;
	return 1;
}

// In a fight without a good gun, or nearly dead: a gun (or shields) close by is worth breaking off for, firing at them
// on the way, as players do after a respawn (not with them right on it)
static object *bot_grab(object *me, object *foe)
{
	player *p = &Players[Player_num];
	int need_gun = !bot_good_gun() || Bot.outgunned, need_shields = f2fl(p->shields) < 70, i;
	object *best = NULL;
	double bs = 0;
	bv pos = bvv(&me->pos);
	fix64 now = timer_query();

	if ((!need_gun && !need_shields) || blen(bsub(bvv(&foe->pos), pos)) < 35)
		return NULL;
	for (i = 0; i <= Highest_object_index; i++)
	{
		object *o = &Objects[i];
		double d, sc;

		if (o->type != OBJ_POWERUP || bot_skipped(i, o->signature, now) ||
		    !((need_gun && bot_is_gun(o->id)) || (need_shields && o->id == POW_SHIELD_BOOST)))
			continue;
		if ((d = blen(bsub(bvv(&o->pos), pos))) > (Bot.outgunned ? 400 : 200) || (sc = bot_worth(o->id) / (d + 60)) <= bs)
			continue;
		bs = sc;
		best = o;
	}
	return best;
}

// On to a powerup (the way there, or straight at it in sight): where to make for; 0 for no way
static int bot_go_to_loot(object *me, object *o, bv *aim, fix64 now)
{
	if (Bot.goal_kind != BG_LOOT || Bot.loot != o - Objects || Bot.loot_sig != o->signature)
	{
		Bot.loot = o - Objects;
		Bot.loot_sig = o->signature;
		Bot.loot_close = 0;
		if (bot_route(me->segnum, o->segnum, 0) < 0)
		{
			Bot.goal_kind = BG_NONE;
			return 0;
		}
		Bot.goal_kind = BG_LOOT;
	}
	if (bot_clear(me, bvv(&o->pos), me->size, NULL, NULL))
	{
		*aim = bvv(&o->pos);
		return 1;
	}
	return Bot.n && bot_follow(me, aim, now);
}

// Pilots dying: killed, in their death roll. Their game says so as the roll starts (the kill: multi_compute_kill
// counts it); their ship stays a ship to everyone until it blows up at the end of it (then a ghost, multi.c). So a
// pilot is dying from when their deaths go up until their ship's gone, and not to be fired at, or hunted.
// Never for longer than a roll lasts (a median 2.1 seconds, kill to new ship), whatever the messages do: once a bot
// held its fire at a pilot alive and well, flying into them, for good.
#define BOT_DYING_MAX 3.0
static int Bot_deaths[MAX_PLAYERS], Bot_deaths_known;
static fix64 Bot_dying_since[MAX_PLAYERS];

static void bot_track_dying(void)
{
	int i;
	fix64 now = timer_query();

	for (i = 0; i < MAX_PLAYERS; i++)
	{
		int d = Players[i].net_killed_total;

		if (Bot_deaths_known && d > Bot_deaths[i])
		{
			Bot_dying[i] = 1;
			Bot_dying_since[i] = now;
		}
		Bot_deaths[i] = d;
		if (Bot_dying[i] && (Players[i].objnum < 0 || Objects[Players[i].objnum].type != OBJ_PLAYER || Players[i].connected != CONNECT_PLAYING ||
		                     secs(now - Bot_dying_since[i]) > BOT_DYING_MAX))
			Bot_dying[i] = 0; // blown up: next time it's a ship, it's a new life
	}
	Bot_deaths_known = 1;
}

static int Bot_paused; // a time out (bot_chat)
// Frames it's fired its gun in since the last log line, by why: in a fight, lobbing at an unwary foe, at where a
// foe just gone is heading, from a hold, on at one just lost sight of, or else
enum { BF_FIGHT, BF_STALK, BF_ICPT, BF_HOLD, BF_BLIND, BF_OTHER, BF_CORNER, BF_N };
static int Bot_fired[BF_N], Bot_fire_why = BF_OTHER;

// BOT_LOG=<file>: what the bot makes of things, a line a second (for finding out why it did something)
static void bot_log(object *me, fix64 now)
{
	static FILE *f;
	static int tried;
	static fix64 next;
	int i;

	if (!tried)
	{
		const char *p = getenv("BOT_LOG");

		tried = 1;
		if (p && *p)
			f = fopen(p, "w");
	}
	if (!f || now < next)
		return;
	if (!next)
		fprintf(f, "guns (damage a second, a level 1 laser 1): laser 1-4 %.2f %.2f %.2f %.2f quad 4 %.2f vulcan %.2f spreadfire %.2f plasma %.2f fusion %.2f\n",
			bot_gun_power(LASER_INDEX, 0, 0), bot_gun_power(LASER_INDEX, 1, 0), bot_gun_power(LASER_INDEX, 2, 0),
			bot_gun_power(LASER_INDEX, 3, 0), bot_gun_power(LASER_INDEX, 3, 1), bot_gun_power(VULCAN_INDEX, 0, 0),
			bot_gun_power(SPREADFIRE_INDEX, 0, 0), bot_gun_power(PLASMA_INDEX, 0, 0), bot_gun_power(FUSION_INDEX, 0, 0));
	next = now + F1_0;
	fprintf(f, "t %.1f me %d dead %d leaving %d goal %d foe %d energy %.0f shields %.0f gun %d seg %d room %.0f hold %d icpt %d hurt %.0f paused %d outgunned %d power %.1f fired %d/%d/%d/%d/%d/%d/%d missiles %d/%d/%d/%d |",
		secs(now), Player_num, Player_is_dead, bot_leaving(), Bot.goal_kind, Bot.foe, f2fl(Players[Player_num].energy),
		f2fl(Players[Player_num].shields), Players[Player_num].primary_weapon, me ? me->segnum : -1,
		me && me->segnum >= 0 ? Bot_room[me->segnum] : 0.0, Bot.hold_until > now, Bot.icpt_until > now, Bot.hurt, Bot_paused, Bot.outgunned, bot_my_power(),
		Bot_fired[BF_FIGHT], Bot_fired[BF_STALK], Bot_fired[BF_ICPT], Bot_fired[BF_HOLD], Bot_fired[BF_BLIND], Bot_fired[BF_OTHER], Bot_fired[BF_CORNER],
		Players[Player_num].secondary_ammo[CONCUSSION_INDEX], Players[Player_num].secondary_ammo[HOMING_INDEX],
		Players[Player_num].secondary_ammo[SMART_INDEX], Players[Player_num].secondary_ammo[MEGA_INDEX]);
	memset(Bot_fired, 0, sizeof(Bot_fired));
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		fprintf(f, " p%d conn %d obj %d type %d deaths %d dying %d enemy %d sees %d;", i, Players[i].connected,
			Players[i].objnum, Players[i].objnum >= 0 ? Objects[Players[i].objnum].type : -1, Players[i].net_killed_total,
			Bot_dying[i], bot_enemy(i) != NULL,
			me && bot_enemy(i) && bot_clear(me, bvv(&Objects[Players[i].objnum].pos), 0, NULL, NULL));
	fprintf(f, "\n");
	fflush(f);
}

// Time out, by chat: "BOT: time out!" (to every pilot whose name starts with "bot", as the game addresses messages;
// or the bot's own name, or "all"), and it holds still, firing at nothing, till "BOT: go" (or "time in", "resume",
// "play"). Anyone may: a pilot, or an observer (whose messages only the host gets: the host bot passes theirs on to
// the rest). It says so, unaddressed (so nobody takes it for an order).
static char Bot_say[2][MAX_MESSAGE_LEN];   // what it's to say next frame (not from in the middle of reading a message)

static void bot_queue_say(const char *text)
{
	int i;

	for (i = 0; i < 2; i++)
		if (!Bot_say[i][0])
		{
			snprintf(Bot_say[i], sizeof(Bot_say[i]), "%s", text);
			return;
		}
}

static void bot_send_said(void)
{
	int i;

	for (i = 0; i < 2; i++)
		if (Bot_say[i][0])
		{
			snprintf(Network_message, MAX_MESSAGE_LEN, "%s", Bot_say[i]);
			Network_message_reciever = 100;
			multi_send_message();
			Bot_say[i][0] = 0;
		}
}

// Whether a word (or words) is in the text as a whole word, any case
static int bot_said(const char *text, const char *word)
{
	size_t n = strlen(word);
	const char *p;

	for (p = text; *p; p++)
		if (!d_strnicmp(p, word, n) && (p == text || !isalnum((unsigned char)p[-1])) && !isalnum((unsigned char)p[n]))
			return 1;
	return 0;
}

void bot_chat(int sender, const char *text, int from_observer)
{
	const char *colon, *cmd;
	size_t to;
	int pause, resume;

	if (!(Game_mode & GM_MULTI) || is_observer() || sender == Player_num || !text)
		return;
	if (from_observer && (colon = strstr(text, ": ")) != NULL)
		text = colon + 2; // an observer's: their name first
	// Addressed (the game's way: a name, or the start of one, up to a callsign long, then ": ") to bots, all, or it
	if ((colon = strstr(text, ": ")) == NULL || colon == text || colon - text > CALLSIGN_LEN)
		return;
	to = colon - text;
	if (!(to == 4 && !d_strnicmp(text, "bots", 4)) && !(to == 3 && !d_strnicmp(text, "all", 3)) &&
	    d_strnicmp(Players[Player_num].callsign, text, to))
		return;
	cmd = colon + 2;
	pause = bot_said(cmd, "time out") || bot_said(cmd, "timeout") || bot_said(cmd, "pause") || bot_said(cmd, "wait") ||
	        bot_said(cmd, "hold") || bot_said(cmd, "stop") || bot_said(cmd, "freeze");
	resume = bot_said(cmd, "time in") || bot_said(cmd, "go") || bot_said(cmd, "resume") || bot_said(cmd, "unpause") ||
	         bot_said(cmd, "play") || bot_said(cmd, "fight") || bot_said(cmd, "continue");
	if (pause == resume)
		return; // neither (or both): not an order it knows
	if (from_observer && multi_i_am_master())
		bot_queue_say(text); // the other bots don't get an observer's messages: passed on
	if (pause && !Bot_paused)
	{
		Bot_paused = 1;
		bot_queue_say("OK, time out - holding still till you say BOT: GO");
	}
	else if (resume && Bot_paused)
	{
		Bot_paused = 0;
		bot_queue_say("Back on");
	}
}

static int bot_alive(object *o)
{
	return o && o->type == OBJ_PLAYER && o->id < MAX_PLAYERS && !Bot_dying[o->id];
}

// How loud a sound is where the listener is (digiobj.c: the way the game plays it, through the mine)
void digi_get_sound_loc(vms_matrix *listener, vms_vector *listener_pos, int listener_seg, vms_vector *sound_pos, int sound_seg,
	fix max_volume, int *volume, int *pan, fix max_distance);

// A sound the game's making (digiobj.c, each one-off sound, before it's played): word of one of the others, if it hears
// it loud enough and it's not its own (its ship, its guns, its shots hitting things). Whose, if it can tell: the pilot
// whose shot it is, or right by it; else (a shot hitting a wall, a door opening) someone's there, as far as it knows.
void bot_hear(int soundnum, int objnum, int segnum, const vms_vector *pos, fix max_volume, fix max_distance)
{
	object *me = ConsoleObject, *src = NULL;
	vms_vector p;
	bv at;
	int volume = 0, pan, i, who = -1;
	double nearest = 40;
	fix64 now = timer_query();

	(void)soundnum;
	if (!GameArg.MplBot || !(Game_mode & GM_MULTI) || !Bot.k || !me || me->type != OBJ_PLAYER || Player_is_dead)
		return;
	if (objnum >= 0)
	{
		if (objnum > Highest_object_index)
			return;
		src = &Objects[objnum];
		p = src->pos;
		segnum = src->segnum;
	}
	else if (pos)
		p = *pos;
	else
		return;
	if (segnum < 0 || segnum > Highest_segment_index)
		return;
	at = bvv(&p);
	// Its own
	if (src == me || blen(bsub(at, bvv(&me->pos))) < 25)
		return;
	if (src && src->type == OBJ_WEAPON && src->ctype.laser_info.parent_num == me - Objects)
		return;
	// Nobody's: the reactor (it fires at ships near it: going to its noise, a bot circled by it, shot at, for
	// good) or a robot, their shots, and anything by them
	if (src && (src->type == OBJ_CNTRLCEN || src->type == OBJ_ROBOT ||
	            (src->type == OBJ_WEAPON && src->ctype.laser_info.parent_type != OBJ_PLAYER)))
		return;
	for (i = 0; i <= Highest_object_index; i++)
	{
		object *o = &Objects[i];
		double d;

		if (o->type != OBJ_WEAPON && o->type != OBJ_CNTRLCEN && o->type != OBJ_ROBOT)
			continue;
		d = blen(bsub(bvv(&o->pos), at));
		if (o->type == OBJ_WEAPON && d < 15 &&
		    (o->ctype.laser_info.parent_num == me - Objects || o->ctype.laser_info.parent_type != OBJ_PLAYER))
			return;
		if (o->type != OBJ_WEAPON && d < f2fl(o->size) + 20)
			return;
	}
	digi_get_sound_loc(&me->orient, &me->pos, me->segnum, &p, segnum, max_volume, &volume, &pan, max_distance);
	if (f2fl(volume) < Bot.k->hear)
		return;
	// Whose
	if (src && src->type == OBJ_PLAYER)
		who = src->id;
	else if (src && src->type == OBJ_WEAPON && src->ctype.laser_info.parent_type == OBJ_PLAYER &&
	         src->ctype.laser_info.parent_num >= 0 && src->ctype.laser_info.parent_num <= Highest_object_index)
		who = Objects[src->ctype.laser_info.parent_num].id;
	else
		for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		{
			object *o = bot_enemy(i);
			double d;

			if (o && (d = blen(bsub(bvv(&o->pos), at))) < nearest)
			{
				nearest = d;
				who = i;
			}
		}
	if (who >= 0 && (who == Player_num || who >= MAX_PLAYERS || !bot_enemy(who)))
		return; // a friend's, or a pilot dying
	// Somebody it can't tell: not over word of somebody it can, just now
	if (who < 0 && Bot.cue_who >= 0 && Bot.cue_time && secs(now - Bot.cue_time) < 3)
		return;
	Bot.cue_pos = at;
	Bot.cue_seg = segnum;
	Bot.cue_who = who;
	Bot.cue_sound = 1;
	Bot.cue_vel = bmk(0, 0, 0);
	Bot.cue_time = now;
}

// On its way, a sound it's just heard: it looks that way (ready to fire), if it's not right behind and there's a
// straight line there
static int bot_look_at_cue(object *me, bv move, bv *nose, fix64 now)
{
	bv pos = bvv(&me->pos), to;

	if (Bot.cue_sound && Bot.cue_who >= 0 && Bot.cue_time > Bot.look_cue && now < Bot.look_until + F1_0 / 2)
		; // still looking at the last: not round to every sound
	else if (Bot.cue_sound && Bot.cue_who >= 0 && Bot.cue_time > Bot.look_cue && secs(now - Bot.cue_time) < 0.3)
	{
		to = bsub(Bot.cue_pos, pos);
		Bot.look_cue = Bot.cue_time;
		if (blen(to) < 200 && bangle(move, to) < 110 && bot_clear(me, Bot.cue_pos, 0, NULL, NULL))
		{
			Bot.look_pos = Bot.cue_pos;
			Bot.look_until = now + (fix64)(BOT_LOOK * F1_0);
		}
	}
	if (now >= Bot.look_until)
		return 0;
	to = bsub(Bot.look_pos, pos);
	if (bangle(move, to) > 150)
	{
		Bot.look_until = 0;
		return 0;
	}
	*nose = bnorm(to);
	return 1;
}

// A door it can open (a door, closed, not locked, and with any key it needs) between a segment and the next
static int bot_closed_door(int seg, int side)
{
	int w = Segments[seg].sides[side].wall_num;

	return w >= 0 && Walls[w].type == WALL_DOOR && Walls[w].state == WALL_DOOR_CLOSED && bot_passable(&Segments[seg], side);
}

static bv bot_door_point(int seg, int side)
{
	vms_vector c;

	compute_center_point_on_side(&c, &Segments[seg], side);
	return bvv(&c);
}

// Whether a shot from the ship would hit that door (its line meets the wall right by the door's middle); how far
static int bot_sees_door(object *me, int seg, int side, double *dist)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p1;
	bv c = bot_door_point(seg, side), pos = bvv(&me->pos);

	p1 = bvms(badd(c, bmul(bnorm(bsub(c, pos)), 8))); // a line just past it: one ending on the door may not meet it
	fq.p0 = &me->pos;
	fq.p1 = &p1;
	fq.startseg = me->segnum;
	fq.rad = 0;
	fq.thisobjnum = me - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	if (find_vector_intersection(&fq, &hit) != HIT_WALL)
		return 0;
	*dist = blen(bsub(c, pos));
	return blen(bsub(bvv(&hit.hit_pnt), c)) < 6;
}

// Whether it's flared (or chosen not to flare) that door lately; and marks it so for a while
static int bot_flared(int seg, int side, fix64 now)
{
	int i;

	for (i = 0; i < 8; i++)
		if (Bot.flared_seg[i] == seg && Bot.flared_side[i] == side && now < Bot.flared_until[i])
			return 1;
	return 0;
}

static void bot_mark_flared(int seg, int side, double for_secs)
{
	Bot.flared_seg[Bot.next_flared] = seg;
	Bot.flared_side[Bot.next_flared] = side;
	Bot.flared_until[Bot.next_flared] = after(for_secs);
	Bot.next_flared = (Bot.next_flared + 1) & 7;
}

// A door to flare, if there's one: closed on its way (to open it before it gets there, not fly into it and wait),
// or, now and then, one it's passing (a noise, or a look at who's behind it)
static void bot_pick_door(object *me, fix64 now)
{
	int i, a = me->segnum;
	double d;

	if (Bot.door_seg >= 0)
		return;
	// On its way, the next few doors
	for (i = Bot.at; i < Bot.n && i < Bot.at + 8; i++)
	{
		int b = Bot.path[i], side;

		for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
			if (Segments[a].children[side] == b)
				break;
		if (side < MAX_SIDES_PER_SEGMENT && bot_closed_door(a, side) && !bot_flared(a, side, now) &&
		    bot_sees_door(me, a, side, &d) && d >= BOT_DOOR_FLARE_NEAR && d <= BOT_DOOR_FLARE_FAR)
		{
			// Whether it flares this one: decided once, by its skill
			bot_mark_flared(a, side, 4);
			if (frand() < Bot.k->door)
			{
				Bot.door_seg = a;
				Bot.door_side = side;
				Bot.door_until = after(1);
			}
			return;
		}
		a = b;
	}
	// One it's passing: of the doors in sight a fair way off, one at random, every so often
	if (Bot.k->check <= 0 || now < Bot.check_at)
		return;
	{
		int pick_seg = -1, pick_side = 0, n = 0, w;

		for (w = 0; w < Num_walls; w++)
		{
			int s = Walls[w].segnum, side = Walls[w].sidenum, on_way = 0;

			if (Walls[w].type != WALL_DOOR || !bot_closed_door(s, side) || bot_flared(s, side, now))
				continue;
			d = blen(bsub(bot_door_point(s, side), bvv(&me->pos)));
			if (d < BOT_CHECK_NEAR || d > BOT_CHECK_FAR)
				continue;
			for (i = Bot.at; i < Bot.n; i++)
				if (Bot.path[i] == s || Bot.path[i] == Segments[s].children[side])
					on_way = 1;
			if (on_way || !bot_sees_door(me, s, side, &d))
				continue;
			if (rand() % ++n == 0)
			{
				pick_seg = s;
				pick_side = side;
			}
		}
		if (pick_seg < 0)
		{
			Bot.check_at = after(1);
			return;
		}
		Bot.door_seg = pick_seg;
		Bot.door_side = pick_side;
		Bot.door_until = after(1);
		bot_mark_flared(pick_seg, pick_side, 15);
		// The next a while off: as often a minute as its skill flares so, on average
		Bot.check_at = after(-log(frand() + 1e-3) * 60 / Bot.k->check);
	}
}

// Turning to a door it's chosen to flare: where to point (0: none, or done); fires once it's lined up
static int bot_door_flare(object *me, bv *nose, fix64 now)
{
	bv c, pos = bvv(&me->pos);

	if (Bot.door_seg < 0)
		return 0;
	if (now > Bot.door_until || !bot_closed_door(Bot.door_seg, Bot.door_side))
	{
		Bot.door_seg = -1; // took too long coming round, or it's open already
		return 0;
	}
	c = bot_door_point(Bot.door_seg, Bot.door_side);
	*nose = bnorm(bsub(c, pos));
	if (bangle(bvv(&me->orient.fvec), *nose) < 3)
	{
		Controls.fire_flare_count = 1;
		Bot.door_seg = -1;
	}
	return 1;
}

// A foe it's just lost sight of: firing on at where they'll be (a little on from where it saw them go), as good
// pilots do, for a second or few. Where to point (0: not now); fires.
static int bot_blind_fire(object *me, bv *nose, fix64 now)
{
	player *pl = &Players[Player_num];
	object *o;
	bv pos = bvv(&me->pos), at;
	double d, off;
	int sec;

	if (Bot.last_foe < 0)
		return 0;
	o = &Objects[Bot.last_foe];
	if (o->signature != Bot.last_foe_sig || !bot_alive(o) || secs(now - Bot.last_seen) > Bot.k->blind_time)
	{
		Bot.last_foe = -1; // dead, dying, or long gone
		return 0;
	}
	if (Bot.blind < 0)
		Bot.blind = frand() < Bot.k->blind; // whether it fires on at them: decided once, by its skill
	if (!Bot.blind)
		return 0;
	// Where they'd be by now (and a little on), going on as they were, through the mine: in sight from here, they
	// may be just behind something (a pillar, a corner they'll come back round); out of sight, they're gone behind
	// a wall, and there's nothing to fire at
	if (bot_predict(Bot.last_pos, Bot.last_seg, Bot.last_vel, secs(now - Bot.last_seen) + BOT_BLIND_LEAD, &at) < 0 ||
	    Bot_pred_cut > 0.4 || !bot_clear(me, at, 0, NULL, NULL))
		return 0; // into a wall going that way (they'll have turned: no telling where), or out of sight
	d = blen(bsub(at, pos));
	*nose = bnorm(bsub(at, pos));
	off = bangle(bvv(&me->orient.fvec), *nose);
	if (pl->primary_weapon != FUSION_INDEX && off < Bot.k->cone * 1.5)
		Controls.fire_primary_state = 1;
	// A missile there now and then: smart missiles find them round the corner
	sec = bot_pick_secondary(d, now);
	if (sec >= 0 && pl->secondary_weapon == sec && now >= Bot.missile_at && pl->secondary_ammo[sec] > 0 && off < 10 && bot_missile_line(me, d) &&
	    (sec == SMART_INDEX || frand() < 0.3))
	{
		Controls.fire_secondary_state = 1;
		Bot.missile_at = after(Bot.k->missile * (0.8 + frand() * 0.8));
	}
	return 1;
}

// One just gone behind a corner or through a door (out of sight, a moment ago): a smart missile at the wall by where
// they went, its blobs to find them on the other side, as players do in a fight at a door. Once a time they're lost
// (by its skill), not at a door closed between (that stops the blobs), not so near it hurts itself. 1: at it.
static int bot_corner_smart(object *me, bv *nose, fix64 now)
{
	player *pl = &Players[Player_num];
	object *o;
	bv pos = bvv(&me->pos), at;
	fvi_query fq;
	fvi_info hit;
	vms_vector p0, p1;
	double off;
	int w;

	if (Bot.last_foe < 0 || Bot.foe_lost == 0 || secs(now - Bot.foe_lost) > 1.8)
		return 0;
	o = &Objects[Bot.last_foe];
	if (o->signature != Bot.last_foe_sig || !bot_alive(o))
		return 0;
	if (Bot.corner_for != Bot.foe_lost)
	{
		Bot.corner_for = Bot.foe_lost; // a new loss: decide whether, once
		Bot.corner_ammo = pl->secondary_ammo[SMART_INDEX];
		Bot.corner_go = Bot.corner_ammo > 0 && frand() < Bot.k->ambush;
	}
	if (!Bot.corner_go)
		return 0;
	if (pl->secondary_ammo[SMART_INDEX] < Bot.corner_ammo)
	{
		Bot.corner_go = 0; // gone
		Bot.missile_at = after(Bot.k->missile * (0.6 + frand() * 0.8));
		return 0;
	}
	// The wall between it and where they are (a little on from where they were last seen)
	at = badd(Bot.last_pos, bmul(Bot.last_vel, fmin(secs(now - Bot.last_seen), 0.5)));
	p0 = bvms(pos);
	p1 = bvms(at);
	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = me->segnum;
	fq.rad = 0;
	fq.thisobjnum = -1;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	if (me->segnum < 0 || find_vector_intersection(&fq, &hit) != HIT_WALL)
		return 0; // nothing in the way (the blind fire's for that), or nowhere to tell
	if (hit.hit_seg >= 0 && hit.hit_side >= 0 && (w = Segments[hit.hit_seg].sides[hit.hit_side].wall_num) >= 0 &&
	    Walls[w].type == WALL_DOOR)
		return 0; // a door shut between
	at = bvv(&hit.hit_pnt);
	if (blen(bsub(at, pos)) < 45 || blen(bsub(at, Bot.last_pos)) > 60)
		return 0; // too near to fire at, or too far from them for its blobs
	if (pl->secondary_weapon != SMART_INDEX)
	{
		if (now < Bot.sec_switch_at)
			return 0;
		select_weapon(SMART_INDEX, 1, 0, 1);
		Bot.sec_switch_at = now + F1_0 * 3 / 2;
	}
	*nose = bnorm(bsub(at, pos));
	off = bangle(bvv(&me->orient.fvec), *nose);
	if (off < 8)
		Controls.fire_secondary_state = 1;
	return 1;
}

// BOT_LOG=<file>: and <file>.fire, a line a frame it fires in: when, why (BF_*), gun or missile, how far its line of
// fire goes before a wall, and the nearest any foe comes to that line (and how far along it), and whether in its sight
// (for finding shots at nothing: a wall with nobody near)
static void bot_log_fire(object *me, fix64 now)
{
	static FILE *f;
	static int tried;
	fvi_query fq;
	fvi_info hit;
	vms_vector p0, p1;
	bv pos, fwd, end;
	double reach, best = 1e9, along = 0;
	int i, seen = 0, who = -1;

	if (!tried)
	{
		const char *p = getenv("BOT_LOG");
		char name[512];

		tried = 1;
		if (p && *p)
		{
			snprintf(name, sizeof(name), "%s.fire", p);
			f = fopen(name, "w");
		}
	}
	if (!f || !me || me->segnum < 0)
		return;
	pos = bvv(&me->pos);
	fwd = bvv(&me->orient.fvec);
	end = badd(pos, bmul(fwd, 1000));
	p0 = bvms(pos);
	p1 = bvms(end);
	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = me->segnum;
	fq.rad = 0;
	fq.thisobjnum = me - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	find_vector_intersection(&fq, &hit);
	reach = blen(bsub(bvv(&hit.hit_pnt), pos));
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		object *o = bot_enemy(i);
		bv to;
		double t, miss;

		if (!o)
			continue;
		to = bsub(bvv(&o->pos), pos);
		t = fmax(0, fmin(reach, bdot(to, fwd)));
		miss = blen(bsub(to, bmul(fwd, t)));
		if (miss < best)
		{
			best = miss;
			along = t;
			who = i;
			seen = bot_clear(me, bvv(&o->pos), 0, NULL, NULL);
		}
	}
	fprintf(f, "%.2f %d %d %d %.0f %.0f %.0f %d %d %.0f\n", secs(now), Bot_fire_why, Controls.fire_primary_state,
		Controls.fire_secondary_state, reach, best, along, who, seen, f2fl(Players[Player_num].shields));
}

void bot_frame(void)
{
	object *me = ConsoleObject, *foe = NULL, *prey = NULL;
	fix64 now = timer_query();
	bv pos, f, aim, move = { 0, 0, 0 }, nose, wall, dodge;
	double dt = f2fl(FrameTime), best = BOT_SEE, nearest = 1e30, ahead, throttle = 1, impact = 0;
	int i, exit_side = 0, exit_seg = -1, leaving, fuel;

	if (!(Game_mode & GM_MULTI) || is_observer() || !me)
		return;
	Bot.k = &Bot_skills[(GameArg.MplBot >= 1 && GameArg.MplBot <= 5 ? GameArg.MplBot : 3) - 1];
	bot_track_dying();
	bot_track_guns();
	bot_log(me, now);
	Controls.fire_primary_state = Controls.fire_secondary_state = 0;
	Controls.fire_flare_count = 0;
	bot_send_said();
	if (Bot_paused && !Player_is_dead)
	{
		// Time out (bot_chat): still, nothing fired, till told to go on
		Controls.heading_time = Controls.pitch_time = Controls.bank_time = 0;
		Controls.forward_thrust_time = Controls.vertical_thrust_time = Controls.sideways_thrust_time = 0;
		Bot.n = Bot.at = 0;
		Bot.goal_kind = BG_NONE;
		Bot.foe = -1;
		Bot.hold_until = 0;
		Bot.fusion_since = 0;
		return;
	}
	if (Player_is_dead)
	{
		// Back in a couple of seconds, all set for a new life
		if (!Bot.dead_since)
			Bot.dead_since = now;
		if (Player_exploded && now - Bot.dead_since > F1_0 * 2)
			Death_sequence_aborted = 1;
		Bot.n = Bot.at = 0;
		Bot.goal_kind = BG_NONE;
		Bot.foe = -1;
		Bot.last_foe = -1;
		Bot.door_seg = -1;
		Bot.turn_speed = 0;
		Bot.fusion_since = 0;
		Bot.hurt = 0;
		Bot.hold_until = 0;
		Bot.icpt_until = 0;
		return;
	}
	Bot.dead_since = 0;
	if (me->type != OBJ_PLAYER)
		return;
	bot_map_level();
	{
		// Shields lost lately: heavy fire (fading over a second or two; none for the new ship's full shields)
		double sh = f2fl(Players[Player_num].shields);

		Bot.hurt = Bot.hurt * exp(-dt / 1.5) + fmax(0, Bot.last_shields - sh);
		Bot.last_shields = sh;
	}
	if (me->segnum >= 0 && me->segnum < MAX_SEGMENTS)
		Bot.seen[me->segnum] = now;
	pos = bvv(&me->pos);
	f = bvv(&me->orient.fvec);
	leaving = bot_leaving() && (exit_seg = bot_exit(&exit_side)) >= 0;

	Controls.heading_time = Controls.pitch_time = Controls.bank_time = 0;
	Controls.forward_thrust_time = Controls.vertical_thrust_time = Controls.sideways_thrust_time = 0;
	Controls.fire_primary_state = 0;
	Controls.fire_secondary_state = 0;

	// A foe: the nearest pilot in sight (the one it's fighting while still in sight, unless another's much nearer);
	// prey: the nearest anywhere, to hunt
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		object *o = bot_enemy(i);
		double d, bias;

		if (!o)
			continue;
		d = blen(bsub(bvv(&o->pos), pos));
		if (d < nearest)
		{
			nearest = d;
			prey = o;
		}
		bias = (o - Objects == Bot.foe && o->signature == Bot.foe_sig) ? 0.7 : 1;
		if (!leaving && d * bias < best && bot_clear(me, bvv(&o->pos), 0, NULL, NULL))
		{
			best = d * bias;
			foe = o;
		}
	}
	if (foe && (foe - Objects != Bot.foe || foe->signature != Bot.foe_sig))
	{
		// Just seen: it takes a moment to react (not to one it lost sight of for a moment)
		if (Bot.foe >= 0 || now - Bot.foe_lost > F1_0)
			Bot.foe_since = now;
		Bot.foe = foe - Objects;
		Bot.foe_sig = foe->signature;
	}
	else if (!foe && Bot.foe >= 0)
	{
		Bot.foe = -1;
		Bot.foe_lost = now;
		if (Bot.last_foe >= 0 && bot_alive(&Objects[Bot.last_foe]) && Objects[Bot.last_foe].signature == Bot.last_foe_sig)
			bot_mark_danger(me, Bot.last_pos, Bot.last_seg, now); // they'll be watching, and firing ahead of it
		// Gone behind something: after them, to where they were heading (not where they went out of sight)
		if (Bot.cue_seg >= 0 && !Bot.cue_sound && Bot.cue_who >= 0)
		{
			Bot.cue_seg = bot_corridor_predict(Bot.cue_seg, Bot.cue_pos, Bot.cue_vel, BOT_CHASE_AHEAD, &Bot.cue_pos);
			Bot.cue_time = now;
		}
	}
	// The foe in sight, kept: where they were, how fast going, when (to fire on at, once out of sight)
	if (foe)
	{
		Bot.last_foe = foe - Objects;
		Bot.last_foe_sig = foe->signature;
		Bot.last_pos = bvv(&foe->pos);
		Bot.last_vel = bvv(&foe->mtype.phys_info.velocity);
		Bot.last_seg = foe->segnum;
		Bot.last_seen = now;
		Bot.blind = -1;
		Bot.door_seg = -1; // fighting: no flares at doors
		Bot.cue_pos = Bot.last_pos;
		Bot.cue_seg = foe->segnum;
		Bot.cue_who = foe->id;
		Bot.cue_sound = 0;
		Bot.cue_vel = Bot.last_vel;
		Bot.cue_time = now;
	}
	if (Bot.cue_who >= 0 && Bot.cue_who < MAX_PLAYERS && Bot_dying[Bot.cue_who])
	{
		Bot.cue_time = 0; // got them
		Bot.cue_who = -1;
	}
	// Outgunned: by the foe in sight; out of sight, by any of the others
	if (foe)
		Bot.outgunned = bot_outgunned(foe->id);
	else
	{
		Bot.outgunned = 0;
		for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
			if (bot_enemy(i) && bot_outgunned(i))
				Bot.outgunned = 1;
	}

	// Stuck: back out for a moment
	if (Bot.backing && now < Bot.backing)
	{
		Controls.forward_thrust_time = -FrameTime;
		Controls.sideways_thrust_time = Bot.back_side * FrameTime / 2;
		return;
	}
	Bot.backing = 0;

	if (foe)
	{
		object *grab = bot_grab(me, foe);
		int fighting = 1, want_grab = grab && (Bot.outgunned || !bot_good_gun());

		Bot.hold_until = 0;
		Bot.icpt_until = 0; // in sight again
		Bot_fire_why = BF_FIGHT;
		// A gun it needs within reach: that, before anything (firing at them on the way)
		if (want_grab && Bot.goal_kind == BG_RETREAT)
		{
			Bot.goal_kind = BG_NONE;
			Bot.n = Bot.at = 0;
		}
		// Heavy fire, low shields, or caught in a tight passage: back to somewhere better, firing at them as it goes
		if (!want_grab)
			bot_retreat_check(me, foe, now);
		if (Bot.goal_kind == BG_RETREAT)
		{
			if (now < Bot.retreat_until && Bot.n && bot_follow(me, &aim, now))
			{
				bot_fight(me, foe, &nose, &move, now, dt);
				move = badd(bnorm(bsub(aim, pos)), bmul(Bot.weave, 0.5));
				fighting = 0;
			}
			else
			{
				Bot.goal_kind = BG_NONE; // there (or long enough): fights from here
				Bot.n = Bot.at = 0;
				Bot.retreat_cool = after(2);
			}
		}
		// One who hasn't seen it: a missile at where they're going (from somewhere it can, out of their sight)
		if (fighting && !want_grab && bot_stalk(me, foe, &nose, &move, now))
		{
			fighting = 0;
			Bot_fire_why = BF_STALK;
		}
		if (!fighting)
			;
		else if (bot_fight(me, foe, &nose, &move, now, dt), (grab = bot_grab(me, foe)) != NULL && bot_go_to_loot(me, grab, &aim, now))
			move = bnorm(bsub(aim, pos)); // to the gun it needs, still firing at them
		else if (bot_starved() && (fuel = bot_fuel(me, &aim, &throttle)) != 0 && (fuel > 0 || (Bot.n && bot_follow(me, &aim, now))))
			move = bnorm(bsub(aim, pos)); // nothing to fire its guns with: to an energy centre, missiles at them meanwhile
		else
		{
			Bot.n = Bot.at = 0;
			Bot.goal_kind = BG_NONE;
		}
	}
	else
	{
		int holding = 0, watching = 0, intercepting = 0, cornering = 0;

		Bot.fusion_since = 0;
		bot_ready_gun(BOT_RANGE, now); // its best gun up, ready for whoever it meets (not the laser it started with)
		if (Bot.goal_kind == BG_STALK)
		{
			Bot.goal_kind = BG_NONE; // out of sight: no more lining up on them
			Bot.n = Bot.at = 0;
		}
		// Falling back, and the foe's out of sight now: on to where it was going, a moment yet
		if (Bot.goal_kind == BG_RETREAT && (now >= Bot.retreat_until || !Bot.n || !bot_follow(me, &aim, now)))
		{
			Bot.goal_kind = BG_NONE;
			Bot.n = Bot.at = 0;
			Bot.retreat_cool = after(2);
		}
		if (Bot.goal_kind == BG_RETREAT)
		{
			move = bnorm(bsub(aim, pos));
			nose = move;
		}
		// Gone round a corner a moment ago: a smart missile after them
		else if (!leaving && bot_corner_smart(me, &nose, now))
		{
			holding = cornering = 1;
			move = bmul(nose, -0.6); // backing off from the corner as it does (they may come straight back round)
		}
		// A foe just gone: to where it can fire on where they're heading, and at it as they get there (not if it needs a
		// gun, outgunned: that first)
		else if (!leaving && !((Bot.outgunned || !bot_good_gun()) && bot_wants_loot(me)) && bot_intercept(me, &nose, &move, now))
		{
			holding = intercepting = 1;
		}
		// Word of one lately: now and then it holds where they'll come into view, firing there as they get there
		else if (!leaving && !bot_wants_loot(me) && bot_hold(me, &nose, &move, now))
		{
			holding = 1;
			throttle = 0.6;
		}
		else
		{
			if (!bot_travel(me, prey, leaving, exit_seg, exit_side, &aim, &throttle, now))
				return;
			move = bnorm(bsub(aim, pos));
			nose = move;
		}
		// A long way clear ahead: strafe-running, as good pilots do (two keys held down, forward and across, a
		// sixth of the time: half as fast again), its nose turned off the way it's going
		if (!holding && Bot.k->weave >= 0.9 && blen(bsub(aim, pos)) > 50 && bdot(f, move) > 0.7 &&
		    bot_clear(me, badd(pos, bmul(move, 60)), me->size, NULL, NULL))
		{
			if (now >= Bot.weave_until || fabs(bdot(Bot.weave, move)) > 0.3)
			{
				Bot.weave = bot_across(move);
				Bot.weave_until = after(1 + frand() * 2);
			}
			nose = bnorm(badd(move, bmul(Bot.weave, 0.75)));
		}
		// A foe just gone out of sight: eyes on where they went, a few seconds, whatever it's doing (sliding sideways or
		// back as it goes), as players do: they'll be back round that corner, or it'll see them again
		{
			object *o = Bot.last_foe >= 0 ? &Objects[Bot.last_foe] : NULL;

			if (!holding && o && o->signature == Bot.last_foe_sig && bot_alive(o) && secs(now - Bot.last_seen) < BOT_WATCH)
			{
				nose = bnorm(bsub(Bot.last_pos, pos));
				watching = 1;
			}
		}
		// A foe just lost sight of: firing on at where they'll be, moving on all the same; else a door to flare
		Bot_fire_why = cornering ? BF_CORNER : intercepting ? BF_ICPT : holding ? BF_HOLD : BF_OTHER;
		if (!intercepting && !cornering && bot_blind_fire(me, &nose, now))
			Bot_fire_why = BF_BLIND;
		else if (!intercepting && !holding && !watching)
		{
			if (!leaving)
				bot_pick_door(me, now);
			if (!bot_door_flare(me, &nose, now))
				bot_look_at_cue(me, move, &nose, now);
		}
	}

	// A shot coming that it's seen: out of its way, whatever else
	dodge = bot_threat(me, now, &impact);
	if (blen(dodge) > 0.5)
	{
		Bot.dodge = dodge;
		Bot.dodge_until = now + (fix64)(fmin(0.7, impact + 0.2) * F1_0); // until it's gone by
	}
	if (now < Bot.dodge_until)
		move = badd(bmul(bnorm(move), 0.25), bmul(Bot.dodge, 1.5));
	// Fighting, dodging, falling back: trichording (by its skill: the better pilots)
	if ((foe || now < Bot.dodge_until || Bot.goal_kind == BG_RETREAT || (me->segnum >= 0 && Bot_danger[me->segnum] > now)) &&
	    Bot.k->dodge >= 0.5 && blen(move) > 0.1)
		move = bot_trichord(me, move, now);

	// A wall just ahead the way it's moving: turned off it (by its facing), more the nearer; fighting, it swerves
	// some other way
	move = bnorm(move);
	if (blen(move) > 0.5 && !bot_clear(me, badd(pos, bmul(move, BOT_FEEL)), me->size, &ahead, &wall) && blen(wall) > 0.5)
	{
		move = bnorm(badd(move, bmul(wall, 1.5 * (1 - ahead / BOT_FEEL))));
		if (foe)
			Bot.weave_until = now;
	}
	if (Controls.fire_primary_state || Controls.fire_secondary_state)
	{
		Bot_fired[Bot_fire_why]++;
		bot_log_fire(me, now);
	}
	bot_turn(me, nose, dt);
	bot_thrust(me, move, throttle);
}
