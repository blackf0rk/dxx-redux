/*
 * Watch mode (-watch): open straight into a netgame as an observer.
 *
 * The watch screen takes the main menu's place. It asks the tracker (and the LAN, and -watch_host)
 * for games, keeps those running this version, and asks to join each one as an observer until a
 * host lets it in. Hosts don't say whether they take observers, so asking is the only way to know;
 * a host that turns us away is skipped for a while. When the game closes (it ended, or the viewer
 * picked another game from the Esc menu), the watch screen comes back and carries on; with -watch_once (the app's
 * Watch, one game) it quits instead. A host that goes quiet mid-level is taken to have gone (host_gone_frame).
 *
 * Join mode (-join <host[:port]>) uses the same screen and steps to join one game as a pilot, for an app
 * that runs the game for its player (Descent Connect): with the player's own pilot (-pilot, made if it's
 * new), straight in, a game in its lobby too. It tells the app how it's going on the same control channel
 * (-watch_control), and the game's message boxes go to the app until the player is in the game. It doesn't
 * move on to other games: if it can't join, it says why and quits, and when the game is over, it quits too.
 */

#ifdef USE_UDP

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>

#include "pstypes.h"
#include "window.h"
#include "args.h"
#include "timer.h"
#include "newmenu.h"
#include "key.h"
#include "player.h"
#include "game.h"
#include "multi.h"
#include "net_udp.h"
#include "playsave.h"
#include "text.h"
#include "vers_id.h"
#include "physfsx.h"
#include "watch.h"
#include "mission.h"
#include "weapon.h"
#include "laser.h"
#include "screens.h"
#include "config.h"
#include "kconfig.h"
#include "mouse.h"
#include "object.h"
#include "gameseg.h"
#include "fvi.h"
#include "wall.h"
#include "switch.h"
#include "cntrlcen.h"
#include "3d.h"
#include "digi.h"
#include "songs.h"
#include "newdemo.h"
#include "gauges.h"
#include "hudmsg.h"
#include "polyobj.h"
#include "bot.h"
#include <time.h>
#include <SDL.h>

// From net_udp.c
extern UDP_netgame_info_lite Active_udp_games[UDP_MAX_NETGAMES];
extern int num_active_udp_games;
extern struct _sockaddr GBcast;
void net_udp_init();
void net_udp_close();
void net_udp_flush();
void net_udp_listen();
void net_udp_request_game_info(struct _sockaddr game_addr, int lite);
void net_udp_reset_connection_statuses();
int net_udp_do_join_game(ubyte join_as_obs);
int udp_open_socket(int socknum, int port);
int udp_dns_filladdr(char *host, int port, struct _sockaddr *sAddr);
#ifdef USE_TRACKER
int udp_tracker_reqgames();
#endif

#define WATCH_SCAN_TIME    (F1_0*3)   // how long to collect games after asking
#define WATCH_CONNECT_TIME (F1_0*5)   // how long a host has to answer
#define WATCH_RETRY_TIME   (F1_0*10)  // how long to wait when there's nothing to watch
#define WATCH_FORMING_TIME (F1_0*3)
#define WATCH_NEXT_GAME    (F1_0*180) // after a game ends, how long its host's next one is waited for as such   // how often to look again while a game is still in its lobby
#define WATCH_SKIP_TIME    (F1_0*120) // how long a game that turned us away is skipped
#define WATCH_MAX_GAMES    20         // games kept for the in-game menu
#define WATCH_MAX_SKIP     32
#define WATCH_PILOT        "watcher"

static void stats_reset(void);

// Replaying a recording made watching (-watch_demo, the end of this file): the app watches it like a game
static struct
{
	int on;
	int closing;          // the app said to quit: the replay ends (newdemo_stop_playback really stops)
	int placed_level;     // the level the camera was put in (where the recording's was): a new level puts it again
	double speed;         // 1 is as recorded
	int game;             // the app's charts start over when this changes: each time the replay goes back
	fix length;           // the whole recording
	int scanning;         // reading it all for its length: its lines aren't for the app
	char stats[ND_WATCH_MAX + 1]; // the last stats line read going somewhere, sent once there
	int stats_n;
	int peeked;           // scrubbed (replay_peek): what builds up is off until a seek reads it all again
	object cam;           // the camera as the last frame read left it, to put back if the level's set up again
	int have_cam;
} Replay;
static void replay_command(const char *cmd);
static int replay_start(void);
void check_and_fix_matrix(vms_matrix *m); // object.c
// The game's mode: replaying, as it was recorded (the replay itself is a demo's)
#define WATCHED_MODE (Replay.on ? Newdemo_game_mode : Game_mode)

enum { WS_IDLE, WS_SCANNING, WS_CONNECTING, WS_JOINING, WS_WATCHING, WS_WAITING, WS_FAILED };

#define JOIN_FAILED_SHOW (F1_0*2)    // join mode: how long a failure is told to the app before quitting

// Join mode (-join): playing, not watching
#define Play (GameArg.MplJoin != NULL)

typedef struct watch_skip
{
	struct _sockaddr addr;
	fix64 until;
} watch_skip;

static struct
{
	int state;
	fix64 since, last_request;
	struct _sockaddr host;       // the game being joined or watched
	int have_direct;
	struct _sockaddr direct;     // -watch_host
	int have_next;
	struct _sockaddr next;       // picked in the in-game menu
	int switching;               // the app asked for another game (ctl_join): leaving this one isn't its end
	int quit, turned_away;
	int refused; // why the host last turned us away: its DUMP_ reason (multi.h) and 1, or 0
	UDP_netgame_info_lite games[WATCH_MAX_GAMES];
	int num_games, candidate;
	int num_forming;             // games still in their lobby (or between levels)
	char forming[NETGAME_NAME_LEN+1];
	fix64 retry;
	watch_skip skip[WATCH_MAX_SKIP];
	int num_skip;
	char line[3][100];
	newmenu_item items[4];
	fix64 over_at;     // when the game being watched ended after its last level (watch_scores): its host is likely
	                   // starting another, so it's waited for (quickly), not given up on
	char notice[200];  // the game's last message box, which the app shows instead (watch_notice)
	fix64 notice_at;
	int busy;          // getting the mission from DMDB (watch_progress)
	char saved[3][100]; // the status lines from before that
	int lobby;         // join mode: waiting in the game's lobby for its host to start it (watch_lobby)
} Watch;

static int same_addr(struct _sockaddr *a, struct _sockaddr *b)
{
	return !memcmp(&a->sin_addr, &b->sin_addr, sizeof(a->sin_addr)) && a->sin_port == b->sin_port;
}

static const char *refused_why(void);

static void set_status(const char *a, const char *b, const char *c)
{
	snprintf(Watch.line[0], sizeof(Watch.line[0]), "%s", a ? a : "");
	snprintf(Watch.line[1], sizeof(Watch.line[1]), "%s", b ? b : "");
	snprintf(Watch.line[2], sizeof(Watch.line[2]), "%s", c ? c : "");
}

static void skip_add(struct _sockaddr *addr)
{
	int i, oldest = 0;

	for (i = 0; i < Watch.num_skip; i++)
		if (same_addr(&Watch.skip[i].addr, addr))
			break;
	if (i == Watch.num_skip)
	{
		if (Watch.num_skip < WATCH_MAX_SKIP)
			Watch.num_skip++;
		else
		{
			for (i = 1; i < WATCH_MAX_SKIP; i++)
				if (Watch.skip[i].until < Watch.skip[oldest].until)
					oldest = i;
			i = oldest;
		}
	}
	Watch.skip[i].addr = *addr;
	Watch.skip[i].until = timer_query() + WATCH_SKIP_TIME;
}

static int skipped(struct _sockaddr *addr)
{
	int i;

	for (i = 0; i < Watch.num_skip; i++)
		if (same_addr(&Watch.skip[i].addr, addr))
			return timer_query() < Watch.skip[i].until;
	return 0;
}

static char Observer_name[CALLSIGN_LEN + 1]; // watching: the viewer's pilot (watch_pilot)

const char *watch_observer_name(void)
{
	return GameArg.MplWatch && !Play && Observer_name[0] ? Observer_name : NULL;
}

// The viewer's pilot: -pilot if given, otherwise a "watcher" pilot made on first use. Joining, the player's own
// pilot (-pilot), made with the game's defaults if they have none yet.
static void watch_pilot(void)
{
	char filename[PATH_MAX];

	if (Players[Player_num].callsign[0])
	{
		if (!Observer_name[0])
			snprintf(Observer_name, sizeof(Observer_name), "%s", Players[Player_num].callsign);
		return;
	}
	if (GameArg.SysPilot && GameArg.SysPilot[0])
	{
		snprintf(Players[Player_num].callsign, CALLSIGN_LEN + 1, "%s", GameArg.SysPilot);
		snprintf(Observer_name, sizeof(Observer_name), "%s", GameArg.SysPilot);
		if (new_player_config())
			write_player_file();
		return;
	}
	strncpy(Players[Player_num].callsign, WATCH_PILOT, CALLSIGN_LEN);
	Players[Player_num].callsign[CALLSIGN_LEN] = 0;
	snprintf(Observer_name, sizeof(Observer_name), "%s", WATCH_PILOT);
	snprintf(filename, sizeof(filename), GameArg.SysUsePlayersDir ? "Players/%s.plr" : "%s.plr", WATCH_PILOT);
	if (PHYSFSX_exists(filename, 0))
		read_player_file();
	else if (new_player_config())
		write_player_file();
}

static int open_network(void)
{
	multi_protocol = MULTI_PROTO_UDP; // the main menu sets this, and watch mode skips it
	net_udp_init();
	if (udp_open_socket(0, GameArg.MplUdpMyPort != 0 ? GameArg.MplUdpMyPort : UDP_PORT_DEFAULT) < 0)
		return 0;

	memset(&GBcast, 0, sizeof(GBcast));
	udp_dns_filladdr(UDP_BCAST_ADDR, UDP_PORT_DEFAULT, &GBcast);

	// -watch_host (or -join), looked up once the network is up (Windows can't before)
	if ((GameArg.MplWatchHost || Play) && !Watch.have_direct)
	{
		char host[128];
		char *colon;
		int port = UDP_PORT_DEFAULT;

		snprintf(host, sizeof(host), "%s", Play ? GameArg.MplJoin : GameArg.MplWatchHost);
		colon = strrchr(host, ':');
		if (colon)
		{
			*colon = 0;
			port = atoi(colon + 1);
		}
		Watch.have_direct = udp_dns_filladdr(host, port, &Watch.direct) >= 0;
		if (!Watch.have_direct)
			GameArg.MplWatchHost = NULL; // it said why; don't ask again
	}

	change_playernum_to(1);
	N_players = 0;
	Network_send_objects = 0;
	Network_sending_extras = 0;
	Network_rejoined = 0;
	Network_status = NETSTAT_BROWSING;
	net_udp_flush();
	net_udp_listen();
	return 1;
}

static void ask_for_games(void)
{
	// A game named on the command line or by the app: that game only
	if (Watch.have_direct)
	{
		net_udp_request_game_info(Watch.direct, 1);
		return;
	}
	net_udp_request_game_info(GBcast, 1);
#ifdef USE_TRACKER
	udp_tracker_reqgames();
#endif
}

// Join mode: the game can't be joined. Says why (the app shows it, with the game's own message, if it had one), and
// quits a moment later (watch_poll, WS_FAILED).
static void join_fail(const char *a, const char *b)
{
	set_status(a, b, "");
	net_udp_close();
	Watch.lobby = 0;
	Watch.state = WS_FAILED;
	Watch.since = timer_query();
}

static void scan(void)
{
	if (!open_network())
	{
		if (Play)
		{
			join_fail("Can't open the network port.", "Is the game already running?");
			return;
		}
		set_status("Can't open the network port.", "Is the game already running?", "Esc: quit");
		Watch.retry = WATCH_RETRY_TIME;
		Watch.state = WS_WAITING;
		Watch.since = timer_query();
		return;
	}
	if (Play && !Watch.have_direct)
	{
		join_fail("Can't find the game's address:", GameArg.MplJoin);
		return;
	}
	num_active_udp_games = 0;
	memset(Active_udp_games, 0, sizeof(Active_udp_games));
	ask_for_games();
	Watch.state = WS_SCANNING;
	Watch.since = Watch.last_request = timer_query();
	if (Play)
		set_status("Looking for the game...", "", "Esc: cancel");
	else if (Watch.have_direct)
		set_status("Asking to watch:", "", "Esc: quit");
	else
		set_status("Looking for games to watch...", "", "Esc: quit");
}

static void connect_to(struct _sockaddr *addr, const char *name)
{
	multi_new_game();
	net_udp_reset_connection_statuses();
	N_players = 0;
	change_playernum_to(1);
	Netgame.players[0].protocol.udp.addr = *addr;
	Netgame.protocol.udp.valid = 0;
	Watch.host = *addr;
	Watch.turned_away = 0;
	Watch.state = WS_CONNECTING;
	Watch.since = timer_query();
	Watch.last_request = 0;
	if (Play)
		set_status("Asking to join:", name, "Esc: cancel");
	else
		set_status("Asking to watch:", name, "Esc: quit");
}

// Join mode: the game is between levels, so it's asked again in a moment
static void join_later(const char *name)
{
	set_status("Waiting for the next level:", name, "Esc: cancel");
	net_udp_close();
	Watch.retry = WATCH_FORMING_TIME;
	Watch.state = WS_WAITING;
	Watch.since = timer_query();
}

// Tries the next game from the last scan, or waits and scans again
static void try_next(void)
{
	char text[100];

	for (; Watch.candidate < Watch.num_games; Watch.candidate++)
		if (!skipped(&Watch.games[Watch.candidate].game_addr))
		{
			connect_to(&Watch.games[Watch.candidate].game_addr, Watch.games[Watch.candidate].game_name);
			return;
		}

	// Joining, there's only the one game
	if (Play)
	{
		if (Watch.num_forming)
			join_later(Watch.forming);
		else
			join_fail("The game didn't answer.", "It may have ended.");
		return;
	}

	Watch.retry = WATCH_RETRY_TIME;
	if (Watch.num_forming)
	{
		// Observers can only join once a game has started, so look again soon
		set_status("Waiting for a game to start:", Watch.forming, "Esc: quit");
		Watch.retry = WATCH_FORMING_TIME;
	}
	else
	{
		if (Watch.have_direct && !Watch.num_games && Watch.over_at && timer_query() - Watch.over_at < WATCH_NEXT_GAME)
		{
			set_status("Waiting for the next game.", "The last one is over.", "Esc: quit");
			Watch.retry = WATCH_FORMING_TIME;
		}
		else if (Watch.have_direct && !Watch.num_games)
			set_status("The game didn't answer.", "It may have ended.", "Esc: quit");
		else if (Watch.have_direct)
			set_status("The game didn't let us in.", refused_why(), "Esc: quit");
		else
		{
			if (Watch.num_games)
				snprintf(text, sizeof(text), "None of %d game%s let us in.", Watch.num_games, Watch.num_games == 1 ? "" : "s");
			else
				snprintf(text, sizeof(text), "No games to watch right now.");
			set_status(text, "Hosts must allow observers.", "Esc: quit");
		}
	}
	net_udp_close();
	Watch.state = WS_WAITING;
	Watch.since = timer_query();
}

// Keeps the games running this version, for joining and the in-game menu
static void take_games(void)
{
	int i;

	Watch.num_games = 0;
	Watch.num_forming = 0;
	for (i = 0; i < num_active_udp_games && Watch.num_games < WATCH_MAX_GAMES; i++)
	{
		UDP_netgame_info_lite *g = &Active_udp_games[i];

		if (g->program_iver[0] != DXX_VERSION_MAJORi || g->program_iver[1] != DXX_VERSION_MINORi || g->program_iver[2] != DXX_VERSION_MICROi)
			continue;
		// A pilot joins a game in its lobby too
		if (Play && g->game_status == NETSTAT_STARTING)
		{
			Watch.games[Watch.num_games++] = *g;
			continue;
		}
		if (g->game_status == NETSTAT_STARTING || g->game_status == NETSTAT_ENDLEVEL)
		{
			// Not joinable yet: an observer asking now would take a player's place in the lobby
			if (!Watch.num_forming++)
				snprintf(Watch.forming, sizeof(Watch.forming), "%s", g->game_name);
			continue;
		}
		if (g->game_status != NETSTAT_PLAYING || g->numconnected == 0)
			continue;
		Watch.games[Watch.num_games++] = *g;
	}
	Watch.candidate = 0;
}

static void join_failed(void)
{
	if (Play)
	{
		join_fail("Couldn't join the game.", "");
		return;
	}
	skip_add(&Watch.host);
	Watch.candidate++;
	if (!open_network())
	{
		scan();
		return;
	}
	try_next();
}

static void watch_poll(void)
{
	fix64 now = timer_query();

	if (Game_wind)
		return;

	switch (Watch.state)
	{
		case WS_SCANNING:
			net_udp_listen();
			if (now >= Watch.last_request + F1_0)
			{
				ask_for_games();
				Watch.last_request = now;
			}
			if (now >= Watch.since + WATCH_SCAN_TIME)
			{
				take_games();
				try_next();
			}
			break;

		case WS_CONNECTING:
			if (now >= Watch.last_request + F1_0)
			{
				net_udp_request_game_info(Watch.host, 0);
				Watch.last_request = now;
			}
			net_udp_listen();
			if (Netgame.protocol.udp.valid == -1 || now >= Watch.since + WATCH_CONNECT_TIME)
			{
				if (Play && Netgame.protocol.udp.valid == -1)
					join_fail("The game runs another version.", "");
				else if (Play)
					join_fail("The game didn't answer.", "It may have ended.");
				else
					join_failed();
				break;
			}
			if (Netgame.protocol.udp.valid != 1)
				break;
			if (Play && Netgame.game_status == NETSTAT_ENDLEVEL)
			{
				join_later(Netgame.game_name);
				break;
			}
			if (Netgame.game_status != NETSTAT_PLAYING && !(Play && Netgame.game_status == NETSTAT_STARTING))
			{
				join_failed();
				break;
			}
			{
				char text[100];

				snprintf(text, sizeof(text), "%.30s", Netgame.mission_title);
				set_status(Play ? "Joining:" : "Joining as an observer:", Netgame.game_name, text);
			}
			Watch.state = WS_JOINING;
			// If joining fails once the level has loaded, closing the game window comes back to the main
			// loop without returning here; the next poll finds WS_JOINING and moves on. Joining a game in its
			// lobby, this waits there (net_udp_wait_for_sync, watch_lobby) until the host starts it.
			net_udp_do_join_game(Play ? 0 : 1);
			Watch.lobby = 0;
			if (Game_wind)
			{
				// In the game; when its window closes, the next poll finds WS_WATCHING
				Watch.state = WS_WATCHING;
				Watch.over_at = 0;
				stats_reset();
				set_status("", "", "");
			}
			else
				join_failed();
			break;

		case WS_JOINING:
			join_failed();
			break;

		case WS_WATCHING:
			// Joining: the game closed (it's over, or the player left it), so the app takes over again
			if (Play)
			{
				Watch.quit = 1;
				break;
			}
			// Watching one game (-watch_once, the app's Watch): it's over, so the session is too, unless the viewer
			// picked another game
			if (GameArg.MplWatchOnce && !Watch.have_next && !Watch.switching && !Watch.turned_away)
			{
				Watch.quit = 1;
				break;
			}
			Watch.switching = 0;
			// The game closed: it ended, we were dropped, or the viewer picked something in the Esc menu
			if (Watch.turned_away)
				skip_add(&Watch.host);
			if (Watch.have_next)
			{
				struct _sockaddr next = Watch.next;
				int i;
				const char *name = "the game";

				Watch.have_next = 0;
				for (i = 0; i < Watch.num_games; i++)
					if (same_addr(&Watch.games[i].game_addr, &next))
						name = Watch.games[i].game_name;
				if (!open_network())
				{
					scan();
					break;
				}
				Watch.candidate = Watch.num_games; // after this one, scan again
				connect_to(&next, name);
			}
			else
				scan();
			break;

		case WS_WAITING:
			if (now >= Watch.since + Watch.retry)
				scan();
			break;

		case WS_FAILED:
			// Long enough for the app to hear why
			if (now >= Watch.since + JOIN_FAILED_SHOW)
				Watch.quit = 1;
			break;

		default:
			scan();
			break;
	}
}


/* ---------- The watch app's control channel (-watch_control <port>) ----------
 *
 * The app listens on 127.0.0.1:<port>. A few times a second the game sends it one line of JSON saying what's on
 * screen (phase, status lines, the game, the players and their scores, who's being followed); the app sends back
 * one-line commands:
 *   follow <n>     follow player n           free         fly free
 *   view first     first-person view         view third   third-person view
 *   join <host[:port]>  watch that game      rescan       look for games again
 *   size <w> <h>   draw at this size (the app's stage, when the game sits inside the app's window)
 *   cam drop       drop a camera where the free camera is (up to 8; the state's "cams" lists them)
 *   cam go <n>     put the free camera at camera n     cam forget <n>   take camera n away
 *   auto 1|0       the auto camera, keeping every pilot in view (any other camera control turns it off)
 *   inset <l> <t> <r> <b>  how much of the picture the app's panels cover from each side (0-1 of its width or
 *                  height): the auto camera keeps the pilots in the rest
 *   quit
 * Only 127.0.0.1 is used, both ways, and commands from anywhere else are ignored.
 */

#ifdef _WIN32
typedef SOCKET ctl_socket;
#define CTL_BAD INVALID_SOCKET
#define ctl_close_socket closesocket
#else
#include <fcntl.h>
typedef int ctl_socket;
#define CTL_BAD (-1)
#define ctl_close_socket close
#endif

#define CTL_INTERVAL (F1_0/4)

static struct
{
	int open;
	ctl_socket sock;
	struct sockaddr_in app;
	fix64 last_sent;
	fix64 volume_at;
	int close_game; // a command asked to leave the game; done from the game's own event
	int want_w, want_h; // a size asked for, applied between frames
} Ctl;

static void ctl_open(void)
{
	struct sockaddr_in me;
#ifdef _WIN32
	WSADATA wsa;
	u_long nonblocking = 1;
#endif

	if (Ctl.open || GameArg.MplWatchControl <= 0 || GameArg.MplWatchControl > 65535)
		return;
#ifdef _WIN32
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return;
#endif
	Ctl.sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (Ctl.sock == CTL_BAD)
		return;
	memset(&me, 0, sizeof(me));
	me.sin_family = AF_INET;
	me.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	me.sin_port = 0;
	if (bind(Ctl.sock, (struct sockaddr *)&me, sizeof(me)) != 0)
	{
		ctl_close_socket(Ctl.sock);
		return;
	}
#ifdef _WIN32
	ioctlsocket(Ctl.sock, FIONBIO, &nonblocking);
#else
	fcntl(Ctl.sock, F_SETFL, fcntl(Ctl.sock, F_GETFL, 0) | O_NONBLOCK);
#endif
	memset(&Ctl.app, 0, sizeof(Ctl.app));
	Ctl.app.sin_family = AF_INET;
	Ctl.app.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	Ctl.app.sin_port = htons((unsigned short)GameArg.MplWatchControl);
	Ctl.open = 1;
}

typedef struct ctl_buf
{
	char s[4096];
	int n;
} ctl_buf;

static void chat_say(const char *text);
static void chat_name(const char *text);

enum { NDW_PILOTS = 1, NDW_GAME = 2, NDW_LINE = 3 }; // what's in a recording's own events (ND_EVENT_WATCH)

// A line for the app that a replay shows again (kills, stats, chat): sent, and kept in the recording, if any
static void ctl_line(const char *s, int n)
{
	if (Ctl.open)
		sendto(Ctl.sock, s, n, 0, (struct sockaddr *)&Ctl.app, sizeof(Ctl.app));
	if (Newdemo_record_all)
		newdemo_record_watch(NDW_LINE, s, n);
}

static void put(ctl_buf *b, const char *text)
{
	int len = (int)strlen(text);

	if (b->n + len >= (int)sizeof(b->s))
		return;
	memcpy(b->s + b->n, text, len);
	b->n += len;
	b->s[b->n] = 0;
}

static void putf(ctl_buf *b, const char *fmt, int value)
{
	char text[32];

	snprintf(text, sizeof(text), fmt, value);
	put(b, text);
}

// A JSON string: the game's text is ASCII plus Latin-1, so anything else is written as \u00XX
static void put_str(ctl_buf *b, const char *text, int max)
{
	char esc[8];
	int i;

	put(b, "\"");
	for (i = 0; text && i < max && text[i]; i++)
	{
		unsigned char c = (unsigned char)text[i];

		if (c == '"' || c == '\\')
		{
			esc[0] = '\\'; esc[1] = (char)c; esc[2] = 0;
		}
		else if (c < 0x20 || c >= 0x7f)
			snprintf(esc, sizeof(esc), "\\u%04x", c);
		else
		{
			esc[0] = (char)c; esc[1] = 0;
		}
		put(b, esc);
	}
	put(b, "\"");
}

// ----- Stats, for the app's charts: shots each pilot fires and the damage they do, by weapon, and each kill -----
//
// Shots are counted as the observer sees them fired (laser.c, Laser_player_fire_spread_delay: quad lasers' harmless
// bolts and smart missiles' blobs aren't shots). Hits and damage are the pilots' own reports of the damage they took
// (multi.c, add_observatory_damage_stat), so they're what really landed. Kills come with the weapon of the killer's
// last hit on the pilot they killed, within a few seconds; failing that, what last hurt them, as the game's own kill
// list names it (gauges.c): a ship's explosion, ramming, lava and so on. All of it starts over each time watching
// starts ("game").

#define STAT_WEAPONS 10 // the five primaries, then the five secondaries (weapon.h's order)
static const char *const Stat_names[STAT_WEAPONS] = {
	"laser", "vulcan", "spreadfire", "plasma", "fusion", "concussion", "homing", "proximity", "smart", "mega"
};
#define STAT_KILL_HIT (F1_0 * 4) // a hit this recent names the weapon of a kill

// What else can hurt a pilot (stat_cause)
static const char *const Stat_causes[] = {
	"explosion", "ramming", "lava", "wall", "overcharge", "robot", "reactor", "flare"
};
enum { CAUSE_EXPLOSION, CAUSE_RAMMING, CAUSE_LAVA, CAUSE_WALL, CAUSE_OVERCHARGE, CAUSE_ROBOT, CAUSE_REACTOR, CAUSE_FLARE };

static struct
{
	int game;
	int shots[MAX_PLAYERS][STAT_WEAPONS];
	int hits[MAX_PLAYERS][STAT_WEAPONS];
	double dmg[MAX_PLAYERS][STAT_WEAPONS];
	double taken[MAX_PLAYERS];
	struct { int by, weapon; fix64 at; } last_hit[MAX_PLAYERS];
	// What last hurt each pilot that wasn't one of the weapons: a Stat_causes index, by whom (a pilot, or -1)
	struct { int by, cause; fix64 at; } last_cause[MAX_PLAYERS];
	fix64 sent_at;
} Stats;

static void stats_reset(void)
{
	int game = Stats.game + 1;

	memset(&Stats, 0, sizeof(Stats));
	Stats.game = game;
}

// The deaths heatmap: where each pilot died on this level, as the kills come (watch_kill), live or in a replay. Drawn
// over the game's view when the app turns it on (heat_marks), so where deaths pile up glows hottest. A new level, or a
// new game (a replay gone back: its kills come again, stats_reset), starts it over.
#define HEAT_MAX 1024
static struct
{
	int on;
	int level, game;
	int n;
	vms_vector pos[HEAT_MAX];
} Heat;

static void heat_level(void)
{
	int game = Replay.on ? Replay.game : Stats.game;

	if (Heat.level != Current_level_num || Heat.game != game)
	{
		Heat.level = Current_level_num;
		Heat.game = game;
		Heat.n = 0;
	}
}

static void heat_add_at(const vms_vector *pos)
{
	heat_level();
	if (Heat.n < HEAT_MAX)
		Heat.pos[Heat.n++] = *pos;
}

// Each death while recording, with its place (heat_add), for the recording's .json (watch_record_done): its level, where
// (in the mine's units, and the segment), who killed whom (-1: the reactor or a robot)
#define REC_DEATHS_MAX 2048
static struct
{
	int n;
	struct { short level, seg, killer, killed; int x, y, z; } d[REC_DEATHS_MAX];
} Rec_deaths;

// Where a pilot died: their ship's place as the kill comes, which is where it blew up
static void heat_add(int killer, int killed)
{
	int objnum = Players[killed].objnum;
	const object *o;

	if (objnum < 0 || objnum > Highest_object_index)
		return;
	o = &Objects[objnum];
	heat_add_at(&o->pos);
	if (Newdemo_state == ND_STATE_RECORDING && Rec_deaths.n < REC_DEATHS_MAX)
	{
		Rec_deaths.d[Rec_deaths.n].level = Current_level_num;
		Rec_deaths.d[Rec_deaths.n].seg = o->segnum;
		Rec_deaths.d[Rec_deaths.n].killer = killer;
		Rec_deaths.d[Rec_deaths.n].killed = killed;
		Rec_deaths.d[Rec_deaths.n].x = f2i(o->pos.x);
		Rec_deaths.d[Rec_deaths.n].y = f2i(o->pos.y);
		Rec_deaths.d[Rec_deaths.n].z = f2i(o->pos.z);
		Rec_deaths.n++;
	}
}

// A weapon's slot (0-9), or -1: flares, robots' weapons. *blob: a smart missile's blob.
static int stat_slot(int id, int *blob)
{
	int i;

	*blob = 0;
	if (id >= LASER_ID_L1 && id <= LASER_ID_L4)
		return 0;
	if (id == PLAYER_SMART_HOMING_ID)
	{
		*blob = 1;
		return 8;
	}
	for (i = 1; i < MAX_PRIMARY_WEAPONS; i++)
		if (Primary_weapon_to_weapon_info[i] == id)
			return i;
	for (i = 0; i < MAX_SECONDARY_WEAPONS; i++)
		if (Secondary_weapon_to_weapon_info[i] == id)
			return 5 + i;
	return -1;
}

void watch_shot(const object *shooter, int weapon_id)
{
	int blob, slot = stat_slot(weapon_id, &blob);

	if (!GameArg.MplWatch || !shooter || shooter->type != OBJ_PLAYER || shooter->id >= MAX_PLAYERS || slot < 0 || blob)
		return;
	Stats.shots[shooter->id][slot]++;
}

// What hurt a pilot, when it isn't one of the weapons: as the game's own kill list has it (gauges.c); -1 for a weapon
static int stat_cause(int killer_type, int damage_type, int source_id)
{
	switch (killer_type)
	{
		case OBJ_ROBOT:
			return CAUSE_ROBOT;
		case OBJ_CNTRLCEN:
			return CAUSE_REACTOR;
		case OBJ_WALL:
			return damage_type == DAMAGE_LAVA ? CAUSE_LAVA : CAUSE_WALL;
		case OBJ_PLAYER:
			break;
		default:
			return -1;
	}
	switch (damage_type)
	{
		case DAMAGE_WEAPON:
		case DAMAGE_BLAST:
			return source_id == SHIP_EXPLOSION_DAMAGE ? CAUSE_EXPLOSION : source_id == FLARE_ID ? CAUSE_FLARE : -1;
		case DAMAGE_COLLISION:
			return CAUSE_RAMMING;
		case DAMAGE_LAVA:
			return CAUSE_LAVA;
		case DAMAGE_OVERCHARGE:
			return CAUSE_OVERCHARGE;
	}
	return -1;
}

void watch_damage(int victim, fix amount, int killer_type, int killer_id, int damage_type, int source_id)
{
	int blob, slot, cause;

	if (!GameArg.MplWatch || victim < 0 || victim >= MAX_PLAYERS || amount <= 0 || damage_type == DAMAGE_SHIELD)
		return;
	Stats.taken[victim] += f2fl(amount);
	cause = stat_cause(killer_type, damage_type, source_id);
	if (cause >= 0)
	{
		Stats.last_cause[victim].by = killer_type == OBJ_PLAYER ? killer_id : -1;
		Stats.last_cause[victim].cause = cause;
		Stats.last_cause[victim].at = GameTime64;
	}
	if (killer_type != OBJ_PLAYER || killer_id < 0 || killer_id >= MAX_PLAYERS ||
		(damage_type != DAMAGE_WEAPON && damage_type != DAMAGE_BLAST))
		return;
	slot = stat_slot(source_id, &blob);
	if (slot < 0)
		return;
	Stats.last_hit[victim].by = killer_id;
	Stats.last_hit[victim].weapon = slot;
	Stats.last_hit[victim].at = GameTime64;
	if (killer_id == victim)
		return; // their own missile's blast: no hit
	Stats.dmg[killer_id][slot] += f2fl(amount);
	if (!blob)
		Stats.hits[killer_id][slot]++;
}

// A pilot killed (multi.c, multi_compute_kill): by a pilot, or by the reactor or a robot (killer -1)
void watch_kill(int killer, int killed)
{
	ctl_buf b;
	int weapon = -1, cause = -1;

	if (!GameArg.MplWatch || !Ctl.open || killed < 0 || killed >= MAX_PLAYERS)
		return;
	heat_add(killer, killed);
	if (killer >= 0 && killer != killed && Stats.last_hit[killed].by == killer && Stats.last_hit[killed].at &&
		GameTime64 - Stats.last_hit[killed].at < STAT_KILL_HIT)
		weapon = Stats.last_hit[killed].weapon;
	// No weapon of the killer's: what last hurt them, if it was the killer (or, for the reactor or a robot, anything
	// that wasn't a pilot; for a suicide, the pilot themself or nothing)
	else if (Stats.last_cause[killed].at && GameTime64 - Stats.last_cause[killed].at < STAT_KILL_HIT &&
		(Stats.last_cause[killed].by == (killer == killed ? killed : killer) ||
		 (Stats.last_cause[killed].by < 0 && (killer < 0 || killer == killed))))
		cause = Stats.last_cause[killed].cause;
	memset(&Stats.last_hit[killed], 0, sizeof(Stats.last_hit[killed]));
	memset(&Stats.last_cause[killed], 0, sizeof(Stats.last_cause[killed]));
	b.n = 0;
	b.s[0] = 0;
	putf(&b, "{\"t\":\"kill\",\"game\":%d", Stats.game);
	putf(&b, ",\"killer\":%d", killer);
	putf(&b, ",\"killed\":%d", killed);
	if (weapon >= 0)
	{
		put(&b, ",\"weapon\":\"");
		put(&b, Stat_names[weapon]);
		put(&b, "\"");
	}
	else if (cause >= 0)
	{
		put(&b, ",\"weapon\":\"");
		put(&b, Stat_causes[cause]);
		put(&b, "\"");
	}
	// Where they died (the mine's units), for a replay's deaths heatmap (heat_replay_kill)
	if (Players[killed].objnum >= 0 && Players[killed].objnum <= Highest_object_index)
	{
		const vms_vector *at = &Objects[Players[killed].objnum].pos;

		putf(&b, ",\"pos\":[%d", f2i(at->x));
		putf(&b, ",%d", f2i(at->y));
		putf(&b, ",%d]", f2i(at->z));
	}
	put(&b, "}\n");
	ctl_line(b.s, b.n);
}

// Each pilot's counts so far, once a second while watching
static void stats_send(void)
{
	ctl_buf b;
	int i, w;

	b.n = 0;
	b.s[0] = 0;
	putf(&b, "{\"t\":\"stats\",\"game\":%d", Stats.game);
	put(&b, ",\"players\":[");
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		put(&b, i ? ",{" : "{");
		putf(&b, "\"id\":%d", i);
		putf(&b, ",\"taken\":%d", (int)(Stats.taken[i] + 0.5));
		put(&b, ",\"shots\":[");
		for (w = 0; w < STAT_WEAPONS; w++)
			putf(&b, w ? ",%d" : "%d", Stats.shots[i][w]);
		put(&b, "],\"hits\":[");
		for (w = 0; w < STAT_WEAPONS; w++)
			putf(&b, w ? ",%d" : "%d", Stats.hits[i][w]);
		put(&b, "],\"dmg\":[");
		for (w = 0; w < STAT_WEAPONS; w++)
			putf(&b, w ? ",%d" : "%d", (int)(Stats.dmg[i][w] + 0.5));
		put(&b, "]}");
	}
	put(&b, "]}\n");
	ctl_line(b.s, b.n);
}

// What a pilot is carrying, as the game's own HUD shows it (gauges.c): observers get it from the pilots' ship
// status packets (multi_do_ship_status) and their shields from the observer data
// The shield a second a pilot's selected primary takes off a ship it keeps hitting, from the game's own weapon table:
// each shot's damage (at this game's difficulty) times the shots a firing, over the time between firings. Not fusion's
// charging up (from a quick tap). For the overlay to say how near a pilot is to dying under fire.
static double primary_dps(const player *p)
{
	int w = p->primary_weapon, id, shots;
	fix wait;

	if (w < 0 || w >= MAX_PRIMARY_WEAPONS)
		return 0;
	id = Primary_weapon_to_weapon_info[w];
	switch (w)
	{
		case LASER_INDEX:
			id += p->laser_level;
			shots = (p->flags & PLAYER_FLAGS_QUAD_LASERS) ? 4 : 2;
			break;
		case VULCAN_INDEX:
			shots = 1;
			break;
		case SPREADFIRE_INDEX:
			shots = 3;
			break;
		default: // plasma, fusion
			shots = 2;
			break;
	}
	wait = Weapon_info[id].fire_wait;
	if (wait <= 0 || Difficulty_level < 0 || Difficulty_level >= NDL)
		return 0;
	return f2fl(Weapon_info[id].strength[Difficulty_level]) * shots / f2fl(wait);
}

// How dangerous a pilot is: the damage they can do over the next few seconds, or as long as they'd last under the
// fire they face if that's sooner (their time to live), as shield a second over those few seconds. Their selected
// primary kept firing while they last (none without the energy or rounds to fire it); their selected missiles, as many
// as they carry and can fire while they last (one at least: a pilot about to die still gets one away). A smart
// missile's blobs count, all of them; a mine, half (it's left to be flown into, not fired at anyone).
#define THREAT_WINDOW 5.0
#define THREAT_SMART_BLOBS 6 // fireball.c, NUM_SMART_CHILDREN
#define THREAT_HITS 0.5      // how much of the fire a pilot faces hits them
#define THREAT_CLOAKED 0.5   // and less, cloaked

// The damage their missiles can do within seconds
static double missile_damage(const player *p, double seconds)
{
	int w = p->secondary_weapon, id, n, can;
	double hit, wait;

	if (w < 0 || w >= MAX_SECONDARY_WEAPONS || Difficulty_level < 0 || Difficulty_level >= NDL)
		return 0;
	n = p->secondary_ammo[w];
	if (n <= 0)
		return 0;
	id = Secondary_weapon_to_weapon_info[w];
	hit = f2fl(Weapon_info[id].strength[Difficulty_level]);
	if (w == SMART_INDEX)
		hit = THREAT_SMART_BLOBS * f2fl(Weapon_info[PLAYER_SMART_HOMING_ID].strength[Difficulty_level]);
	else if (w == PROXIMITY_INDEX)
		hit /= 2;
	wait = f2fl(Weapon_info[id].fire_wait);
	can = wait > 0 ? (int)(seconds / wait) + 1 : n;
	return (n < can ? n : can) * hit;
}

// Their selected primary's damage a second, when they can fire it
static double usable_dps(const player *p)
{
	if (p->primary_weapon == VULCAN_INDEX ? p->primary_ammo[VULCAN_INDEX] <= 0 : p->energy <= 0)
		return 0;
	return primary_dps(p);
}

// What their weapons can do, whatever their shield: a second, over THREAT_WINDOW
static double firepower(const player *p)
{
	return usable_dps(p) + missile_damage(p, THREAT_WINDOW) / THREAT_WINDOW;
}

static int is_alive(const player *p)
{
	return p->connected == CONNECT_PLAYING && p->objnum >= 0 && p->objnum <= Highest_object_index &&
	       Objects[p->objnum].type == OBJ_PLAYER;
}

static double threat(int pnum)
{
	const player *p = &Players[pnum];
	double incoming = 0, live, f;
	int i;

	if (!is_alive(p))
		return 0;
	// The fire they face: the most any other pilot (the other team, in a team game) can put out, as much as hits
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		if (i == pnum || (Netgame.max_numobservers && i == OBSERVER_PLAYER_ID) || !is_alive(&Players[i]))
			continue;
		if ((Game_mode & GM_TEAM) && get_team(i) == get_team(pnum))
			continue;
		f = firepower(&Players[i]);
		if (f > incoming)
			incoming = f;
	}
	incoming *= THREAT_HITS * ((p->flags & PLAYER_FLAGS_CLOAKED) ? THREAT_CLOAKED : 1);
	live = incoming > 0 ? f2fl(p->shields) / incoming : THREAT_WINDOW;
	// Invulnerable: what's left of it first (when it isn't known here, all of it)
	if (p->flags & PLAYER_FLAGS_INVULNERABLE)
	{
		fix64 gone = GameTime64 - p->invulnerable_time;

		live += p->invulnerable_time > 0 && gone >= 0 && gone < INVULNERABLE_TIME_MAX ?
			f2fl((fix)(INVULNERABLE_TIME_MAX - gone)) : THREAT_WINDOW;
	}
	if (live > THREAT_WINDOW)
		live = THREAT_WINDOW;
	if (live < 0)
		live = 0;
	return (usable_dps(p) * live + missile_damage(p, live)) / THREAT_WINDOW;
}

static void put_loadout(ctl_buf *b, const player *p)
{
	int i;

	putf(b, ",\"shields\":%d", f2ir(p->shields));
	putf(b, ",\"dps\":%d", (int)(primary_dps(p) + 0.5));
	putf(b, ",\"firepower\":%d", (int)(firepower(p) + 0.5));
	putf(b, ",\"threat\":%d", (int)(threat((int)(p - Players)) + 0.5));
	putf(b, ",\"energy\":%d", f2ir(p->energy));
	putf(b, ",\"primary\":%d", p->primary_weapon);
	putf(b, ",\"primaries\":%d", p->primary_weapon_flags);
	putf(b, ",\"laser\":%d", p->laser_level + 1);
	putf(b, ",\"quad\":%d", (p->flags & PLAYER_FLAGS_QUAD_LASERS) ? 1 : 0);
	putf(b, ",\"vulcan\":%d", f2i(p->primary_ammo[VULCAN_INDEX] * VULCAN_AMMO_SCALE));
	putf(b, ",\"secondary\":%d", p->secondary_weapon);
	put(b, ",\"secondaries\":[");
	for (i = 0; i < MAX_SECONDARY_WEAPONS; i++)
		putf(b, i ? ",%d" : "%d", p->secondary_ammo[i]);
	put(b, "]");
	// How much of each they can carry (the overlay shows how full they are): the game's own limits, twice them with
	// an ammo rack where the game has one (Descent 2)
	{
		int rack = 1;
#ifdef PLAYER_FLAGS_AMMO_RACK
		if (p->flags & PLAYER_FLAGS_AMMO_RACK)
			rack = 2;
#endif
		putf(b, ",\"vulcan_max\":%d", f2i(Primary_ammo_max[VULCAN_INDEX] * rack * VULCAN_AMMO_SCALE));
		put(b, ",\"secondaries_max\":[");
		for (i = 0; i < MAX_SECONDARY_WEAPONS; i++)
			putf(b, i ? ",%d" : "%d", Secondary_ammo_max[i] * rack);
		put(b, "]");
	}
	putf(b, ",\"cloaked\":%d", (p->flags & PLAYER_FLAGS_CLOAKED) ? 1 : 0);
	putf(b, ",\"invulnerable\":%d", (p->flags & PLAYER_FLAGS_INVULNERABLE) ? 1 : 0);
}

static void put_cams(ctl_buf *b);
static int auto_on(void);

#define WATCH_NOTICE_SHOW (F1_0 * 12)
static int Scores_up; // the scores screen between levels or at the end (kmatrix.c, watch_scores)

static const char *phase_name(void)
{
	if (Game_wind && Replay.on)
		return Scores_up ? "scores" : "watching";
	if (Game_wind && Watch.state == WS_WATCHING)
		return Scores_up ? "scores" : Play ? "playing" : "watching";
	if (Watch.busy && !Game_wind)
		return "downloading"; // getting the mission from DMDB (watch_progress)
	if (Watch.lobby && !Game_wind)
		return "lobby"; // joining: in the game's lobby, waiting for its host to start it
	switch (Watch.state)
	{
		case WS_FAILED:     return "failed";
		case WS_SCANNING:   return "scanning";
		case WS_CONNECTING: return "connecting";
		case WS_JOINING:    return "joining";
		case WS_WAITING:    return Watch.num_forming ? "lobby" : "waiting";
		default:            return "starting";
	}
}

// How long the host's been silent, while watching a game whose host can go quiet without a word (host_gone_frame
// says when that's too long); 0 when it isn't being timed: not watching, between levels, or already leaving.
#define WATCH_HOST_SILENT (F1_0 * 10)
#define WATCH_SETTLE (F1_0 * 5) // just in, the list may not be filled in yet
#define WATCH_HOST_LOST_SHOW (F1_0 * 2) // a stall the app says (ctl_send_state): shorter ones are only lag
static fix64 host_silence(void)
{
	fix64 now = timer_query(), heard = Obs_host_heard;

	if (!Game_wind || Replay.on || Watch.state != WS_WATCHING || !(Game_mode & GM_MULTI) || !is_observer() ||
	    multi_i_am_master() || Scores_up || Ctl.close_game)
		return 0;
	if (heard < Watch.since)
		heard = Watch.since; // since we joined, not some earlier game
	return now > heard ? now - heard : 0;
}

static void ctl_send_state(void)
{
	ctl_buf b;
	int i, watching = Game_wind && ((Watch.state == WS_WATCHING && (Game_mode & GM_MULTI)) || Replay.on) && !Ctl.close_game;

	b.n = 0;
	b.s[0] = 0;
	put(&b, "{\"t\":\"state\",\"phase\":\"");
	put(&b, phase_name());
	put(&b, "\",\"status\":[");
	for (i = 0; i < 3; i++)
	{
		if (i)
			put(&b, ",");
		put_str(&b, Watch.line[i], sizeof(Watch.line[i]));
	}
	put(&b, "]");
	if (Watch.notice[0] && timer_query() - Watch.notice_at < WATCH_NOTICE_SHOW && timer_query() >= Watch.notice_at)
	{
		put(&b, ",\"notice\":");
		put_str(&b, Watch.notice, sizeof(Watch.notice));
	}
	putf(&b, ",\"volume\":%d", Watch_volume);
	// The host gone quiet (lost packets, or its game died): how long, and how long before it's taken to have gone and
	// the game's left (host_gone_frame), in milliseconds; the app counts it down
	{
		fix64 quiet = host_silence();
		if (quiet >= WATCH_HOST_LOST_SHOW)
		{
			putf(&b, ",\"host_lost\":{\"silent\":%d", (int)((quiet * 1000) >> 16));
			putf(&b, ",\"left\":%d}", quiet < WATCH_HOST_SILENT ? (int)(((WATCH_HOST_SILENT - quiet) * 1000) >> 16) : 0);
		}
	}
	if (watching)
	{
		put(&b, ",\"game\":{\"name\":");
		put_str(&b, Netgame.game_name, NETGAME_NAME_LEN);
		put(&b, ",\"mission\":");
		put_str(&b, Netgame.mission_title, MISSION_NAME_LEN);
		putf(&b, ",\"level\":%d", Current_level_num);
		putf(&b, ",\"mode\":%d", Netgame.gamemode);
		putf(&b, ",\"teams\":%d", (WATCHED_MODE & GM_TEAM) ? 1 : 0);
		// The kill goal that ends the level, if the host set one (each pilot's count toward it is goal_count)
		if (Netgame.KillGoal)
			putf(&b, ",\"goal\":%d", Netgame.KillGoal * 10);
		// On the scores screen: whether that was the mission's last level (the game is over)
		if (Scores_up)
			putf(&b, ",\"final\":%d", Current_mission && Current_level_num == Last_level ? 1 : 0);
		put(&b, "}");
		if (Replay.on)
		{
			// Where the replay is and how long it is (milliseconds), whether it's paused or at the end, its speed (%)
			putf(&b, ",\"replay\":{\"t\":%d", (int)(((long long)newdemo_replay_time() * 1000) >> 16));
			putf(&b, ",\"len\":%d", (int)(((long long)Replay.length * 1000) >> 16));
			putf(&b, ",\"paused\":%d", Newdemo_vcr_state == ND_STATE_PAUSED ? 1 : 0);
			putf(&b, ",\"end\":%d", newdemo_replay_at_end() ? 1 : 0);
			putf(&b, ",\"speed\":%d", (int)(Replay.speed * 100 + 0.5));
			put(&b, ",\"file\":");
			put_str(&b, GameArg.MplWatchDemo, 200);
			put(&b, "}");
		}
		putf(&b, ",\"following\":%d", is_observing_player() ? Current_obs_player : -1);
		putf(&b, ",\"third\":%d", Obs_at_distance ? 1 : 0);
		putf(&b, ",\"auto\":%d", auto_on());
		// The deaths heatmap, while it's on: how many deaths it has on this level
		if (Heat.on)
		{
			heat_level();
			putf(&b, ",\"heat\":%d", Heat.n);
		}
		put_cams(&b);
		put(&b, ",\"players\":[");
		for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		{
			if (i)
				put(&b, ",");
			putf(&b, "{\"id\":%d,\"name\":", i);
			put_str(&b, Players[i].callsign, CALLSIGN_LEN);
			putf(&b, ",\"kills\":%d", Players[i].net_kills_total);
			putf(&b, ",\"deaths\":%d", Players[i].net_killed_total);
			// Toward the kill goal: kills less suicides (multi.c, multi_compute_kill)
			putf(&b, ",\"goal_count\":%d", Players[i].KillGoalCount);
			putf(&b, ",\"team\":%d", (WATCHED_MODE & GM_TEAM) ? get_team(i) : -1);
			putf(&b, ",\"color\":%d", (WATCHED_MODE & GM_TEAM) ? get_color_for_team(get_team(i)) : Netgame.players[i].color);
			putf(&b, ",\"playing\":%d", Players[i].connected == CONNECT_PLAYING ? 1 : 0);
			// How a pilot not playing left the level: 5 escape tunnel, 6 escaped, 3 died in the mine (multi.h)
			if (Players[i].connected != CONNECT_PLAYING)
				putf(&b, ",\"connected\":%d", Players[i].connected);
			// Ping to the host, when the host sends its list (net_udp_ping_frame); the host's own pilot has none
			if (!Replay.on && observer_has_pings() && i != multi_who_is_master())
				putf(&b, ",\"ping\":%d", Netgame.players[i].ping);
			// Seconds since this observer last heard from the pilot (the host forwards their ship data): a pilot whose
			// game died without a word stays "playing", as observers don't time pilots out (net_udp_timeout_check)
			if (!Replay.on && is_observer() && Players[i].connected == CONNECT_PLAYING && i != Player_num && Netgame.players[i].LastPacketTime)
				putf(&b, ",\"heard\":%d", (int)((timer_query() - Netgame.players[i].LastPacketTime) / F1_0));
			// A computer opponent (bot.h: by its rank), for the app and the recorder to tell bot-only games
			if (bot_is_pilot_bot(i))
				put(&b, ",\"bot\":1");
			put_loadout(&b, &Players[i]);
			put(&b, "}");
		}
		put(&b, "]");
	}
	put(&b, "}\n");
	sendto(Ctl.sock, b.s, b.n, 0, (struct sockaddr *)&Ctl.app, sizeof(Ctl.app));
}

// Watch this game next: in the game, leave it first (the watch screen then asks this host only)
static void ctl_join(const char *where)
{
	char host[128];
	char *colon;
	int port = UDP_PORT_DEFAULT;
	struct _sockaddr addr;

	snprintf(host, sizeof(host), "%s", where);
	colon = strrchr(host, ':');
	if (colon)
	{
		*colon = 0;
		port = atoi(colon + 1);
	}
	if (port <= 0 || port > 65535 || udp_dns_filladdr(host, port, &addr) < 0)
		return;
	Watch.direct = addr;
	Watch.have_direct = 1;
	Watch.have_next = 0;
	Watch.num_skip = 0; // the viewer asked for it: try even a game that turned us away
	if (Game_wind)
	{
		Watch.switching = 1;
		Ctl.close_game = 1;
	}
	else
		scan();
}

// The watching keys the app passes on (kc_set_controls in kconfig.c binds them): nothing else reaches the game
static int flying_key(int code)
{
	switch (code)
	{
		case KEY_W: case KEY_S: case KEY_A: case KEY_D: case KEY_Q: case KEY_E:
		case KEY_SPACEBAR: case KEY_LCTRL: case KEY_RCTRL:
			return 1;
	}
	return 0;
}

// Looking around while following a pilot (dxx-redux issue 152): the app's mouse turns the view away from where
// they're facing, and it turns back on its own a moment after the mouse stops.
#define LOOK_PER_DOT 0x28 // a 16-bit angle a mouse dot (a quarter turn is 0x4000)
#define LOOK_MAX_P 0x3800
#define LOOK_MAX_H 0x7800
#define LOOK_HOLD (F1_0 + F1_0/2)
static struct { int p, h; fix64 moved; } Look;

static int look_clamp(int v, int max)
{
	return v < -max ? -max : v > max ? max : v;
}

// The view's turn away from the followed pilot's, or zero
void watch_look(vms_angvec *a)
{
	a->p = (fixang)Look.p;
	a->b = 0;
	a->h = (fixang)Look.h;
}

static void look_frame(void)
{
	fix keep;

	if (!Look.p && !Look.h)
		return;
	if (!is_observing_player())
	{
		Look.p = Look.h = 0;
		return;
	}
	if (timer_query() - Look.moved < LOOK_HOLD)
		return;
	// Back to their view in about a third of a second
	keep = F1_0 - (FrameTime * 8 > F1_0 ? F1_0 : FrameTime * 8);
	Look.p = fixmul(Look.p, keep);
	Look.h = fixmul(Look.h, keep);
	if (abs(Look.p) < 0x40 && abs(Look.h) < 0x40)
		Look.p = Look.h = 0;
}

// The app's orbit mode, for the free camera, like a CAD program's turntable. Every drag and zoom works from a point in
// the mine: the wall under the mouse where the drag began ("pick", sent at the press; the middle of the view without
// one), or from outside the mine, as far as the mine's middle. Dragging moves the camera across the view so that point
// keeps up with the mouse; dragging with the other button swings the camera around it, turning about the mine's up
// and tipping over the top, never rolling, so the mine stays level and the point stays where it is in the picture;
// zooming steps toward the wall under the mouse (a quarter of the way at a time, so never through it) or back. The
// camera can leave the mine: observers draw all of it, so from outside it's a cutaway.
#define ORBIT_PER_DOT 0x50 // a 16-bit angle a mouse dot: a half turn is about 400 dots
#define ORBIT_MAX_P 0x3c00 // as far over the top or under as the camera tips: short of straight down
#define DRAG_GAP (F1_0 / 4) // a pause this long starts a new drag, looking again at what's ahead
// pivot, and how deep in the view it is; pick: the point of the picture the next drag starts from (thousandths);
// picked: the app sends picks, so only a pick moves the pivot
static struct { vms_vector pivot; fix depth; fix64 last; int pick, picked, px, py; } Drag;
extern fix Canv_w2, Canv_h2; // half the last picture's width and height (3d/globvars.h)

static void cam_move_to(const vms_vector *pos)
{
	int seg = find_point_seg((vms_vector *)pos, ConsoleObject->segnum);

	ConsoleObject->pos = *pos;
	if (seg >= 0 && seg != ConsoleObject->segnum)
		obj_relink(ConsoleObject - Objects, seg);
	// No drift from flying after a drag
	ConsoleObject->mtype.phys_info.velocity = vmd_zero_vector;
	ConsoleObject->mtype.phys_info.rotvel = vmd_zero_vector;
}

static int free_camera(void)
{
	return Game_wind && window_get_front() == Game_wind && is_observer() && !is_observing_player() && ConsoleObject;
}

// Turns the camera to look along its own heading and pitch with no roll, the mine's up (+y) up
static void cam_level(vms_angvec *a)
{
	vms_angvec at;

	vm_extract_angles_vector(&at, &ConsoleObject->orient.fvec);
	at.b = 0;
	if (a)
		*a = at;
	vm_angles_2_matrix(&ConsoleObject->orient, &at);
}

// The way from the camera through a point of the last picture drawn (thousandths of its width and height)
static void cam_ray(int px, int py, vms_vector *dir)
{
	int w = Screen_3d_window.cv_bitmap.bm_w, h = Screen_3d_window.cv_bitmap.bm_h;

	if (w <= 0 || h <= 0)
	{
		*dir = ConsoleObject->orient.fvec;
		return;
	}
	g3_point_2_vec(dir, (short)(px * w / 1000), (short)(py * h / 1000));
}

typedef struct { double x, y, z; } dvec;

static dvec dv(const vms_vector *v)
{
	dvec r;

	r.x = f2fl(v->x);
	r.y = f2fl(v->y);
	r.z = f2fl(v->z);
	return r;
}

static dvec dsub(dvec a, dvec b)
{
	dvec r;

	r.x = a.x - b.x;
	r.y = a.y - b.y;
	r.z = a.z - b.z;
	return r;
}

static dvec dcross(dvec a, dvec b)
{
	dvec r;

	r.x = a.y * b.z - a.z * b.y;
	r.y = a.z * b.x - a.x * b.z;
	r.z = a.x * b.y - a.y * b.x;
	return r;
}

static double ddot(dvec a, dvec b)
{
	return a.x * b.x + a.y * b.y + a.z * b.z;
}

// How far along the way from o in d the triangle abc is, when the side of it facing in (the inside of its segment)
// faces back along d, as the picture draws it; -1 when it misses or faces away
static double ray_tri(dvec o, dvec d, dvec a, dvec b, dvec c, dvec in)
{
	dvec e1 = dsub(b, a), e2 = dsub(c, a), n = dcross(e1, e2), p, s, q;
	double det, u, v, t, facing = ddot(n, d);

	if (ddot(n, dsub(in, a)) < 0)
		facing = -facing;
	if (facing >= 0)
		return -1;
	p = dcross(d, e2);
	det = ddot(e1, p);
	if (det > -1e-9 && det < 1e-9)
		return -1;
	s = dsub(o, a);
	u = ddot(s, p) / det;
	if (u < 0 || u > 1)
		return -1;
	q = dcross(s, e1);
	v = ddot(d, q) / det;
	if (v < 0 || u + v > 1)
		return -1;
	t = ddot(e2, q) / det;
	return t > 0 ? t : -1;
}

// From outside the mine, where fvi can't go: how far along a way out from the camera the first surface drawn is, every
// side with nothing through it (or a wall) that faces the camera, as the cutaway shows them; 0 when there's none
static fix cam_hit_outside(const vms_vector *dir)
{
	dvec o = dv(&ConsoleObject->pos), d = dv(dir);
	double best = -1;
	int i, s, k;

	for (i = 0; i <= Highest_segment_index; i++)
	{
		segment *seg = &Segments[i];
		vms_vector mid;
		dvec in, v[4];

		compute_segment_center(&mid, seg);
		in = dv(&mid);
		for (s = 0; s < MAX_SIDES_PER_SEGMENT; s++)
		{
			double t1, t2;

			if (IS_CHILD(seg->children[s]) &&
			    (seg->sides[s].wall_num < 0 || Walls[seg->sides[s].wall_num].type == WALL_OPEN))
				continue;
			for (k = 0; k < 4; k++)
				v[k] = dv(&Vertices[seg->verts[(int)Side_to_verts[s][k]]]);
			// The two triangles the side is drawn as
			if (seg->sides[s].type == SIDE_IS_TRI_13)
			{
				t1 = ray_tri(o, d, v[0], v[1], v[3], in);
				t2 = ray_tri(o, d, v[1], v[2], v[3], in);
			}
			else
			{
				t1 = ray_tri(o, d, v[0], v[1], v[2], in);
				t2 = ray_tri(o, d, v[0], v[2], v[3], in);
			}
			if (t1 > 0 && (best < 0 || t1 < best))
				best = t1;
			if (t2 > 0 && (best < 0 || t2 < best))
				best = t2;
		}
	}
	return best < 0 ? 0 : fl2f(best);
}

// How far along a way out from the camera the first wall is; outside the mine, the first surface the cutaway shows
// there, or as far as the mine's middle when it shows none
static fix cam_hit(const vms_vector *dir)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector ahead;
	fix d;

	if (find_point_seg(&ConsoleObject->pos, ConsoleObject->segnum) < 0)
	{
		vms_vector lo = Vertices[0], hi = Vertices[0], mid;
		int i;

		d = cam_hit_outside(dir);
		if (d > 0)
			return d < F1_0 * 4 ? F1_0 * 4 : d;

		for (i = 1; i <= Highest_vertex_index; i++)
		{
			const vms_vector *v = &Vertices[i];
			if (v->x < lo.x) lo.x = v->x; if (v->x > hi.x) hi.x = v->x;
			if (v->y < lo.y) lo.y = v->y; if (v->y > hi.y) hi.y = v->y;
			if (v->z < lo.z) lo.z = v->z; if (v->z > hi.z) hi.z = v->z;
		}
		vm_vec_avg(&mid, &lo, &hi);
		vm_vec_sub2(&mid, &ConsoleObject->pos);
		d = vm_vec_dot(&mid, dir);
		return d < F1_0 * 20 ? F1_0 * 20 : d;
	}
	vm_vec_scale_add(&ahead, &ConsoleObject->pos, dir, F1_0 * 2000);
	fq.p0 = &ConsoleObject->pos;
	fq.p1 = &ahead;
	fq.startseg = ConsoleObject->segnum;
	fq.rad = 0;
	fq.thisobjnum = ConsoleObject - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	if (find_vector_intersection(&fq, &hit) == HIT_NONE)
		return F1_0 * 2000;
	d = vm_vec_dist(&hit.hit_pnt, &ConsoleObject->pos);
	return d < F1_0 * 4 ? F1_0 * 4 : d;
}

// The point a drag works around: under the mouse at the press, kept for the whole press however long the mouse rests
// (a pause used to pick again, from the middle of the view, so far off the camera swung around something else).
// Without a pick (an app that doesn't send one) it's ahead, found again after a pause. The camera levels out (from
// flying, it may be rolled).
static void drag_start(void)
{
	fix64 now = timer_query();

	if (Drag.pick || (!Drag.picked && (now - Drag.last > DRAG_GAP || now < Drag.last)))
	{
		vms_vector dir, to;

		if (Drag.pick)
			cam_ray(Drag.px, Drag.py, &dir);
		else
			dir = ConsoleObject->orient.fvec;
		Drag.picked |= Drag.pick;
		Drag.pick = 0;
		vm_vec_scale_add(&Drag.pivot, &ConsoleObject->pos, &dir, cam_hit(&dir));
		cam_level(NULL);
		vm_vec_sub(&to, &Drag.pivot, &ConsoleObject->pos);
		Drag.depth = vm_vec_dot(&to, &ConsoleObject->orient.fvec);
		if (Drag.depth < F1_0 * 4)
			Drag.depth = F1_0 * 4;
	}
	Drag.last = now;
}

// Moves the camera across the view: the picture follows the mouse, the point the drag began on keeping up with it.
// Side to side stays level.
static void cam_pan(int dx, int dy)
{
	vms_vector pos = ConsoleObject->pos;
	fix per_x, per_y;

	drag_start();
	// How far a pixel is across the view as deep as the point (g3_point_2_vec, the other way)
	per_x = Canv_w2 > 0 ? fixdiv(fixmuldiv(Drag.depth, Matrix_scale.z, Matrix_scale.x), Canv_w2) : 0;
	per_y = Canv_h2 > 0 ? fixdiv(fixmuldiv(Drag.depth, Matrix_scale.z, Matrix_scale.y), Canv_h2) : 0;
	vm_vec_scale_add2(&pos, &ConsoleObject->orient.rvec, -per_x * dx);
	vm_vec_scale_add2(&pos, &ConsoleObject->orient.uvec, per_y * dy);
	vm_vec_add2(&Drag.pivot, &pos);
	vm_vec_sub2(&Drag.pivot, &ConsoleObject->pos);
	cam_move_to(&pos);
}

// Swings the camera around the point the drag began on, which stays put in the picture: across turns about the
// mine's up, up and down tips the camera over the top or under
static void cam_orbit(int dx, int dy)
{
	vms_vector off, pos;
	vms_angvec a;
	vms_matrix *m = &ConsoleObject->orient;
	fix lx, ly, lz;
	int p;

	drag_start();
	cam_level(&a);
	// Where the camera is from the point, in the camera's own terms, so it's the same after the turn
	vm_vec_sub(&off, &ConsoleObject->pos, &Drag.pivot);
	lx = vm_vec_dot(&off, &m->rvec);
	ly = vm_vec_dot(&off, &m->uvec);
	lz = vm_vec_dot(&off, &m->fvec);
	p = (short)a.p + dy * ORBIT_PER_DOT;
	a.p = (fixang)(p < -ORBIT_MAX_P ? -ORBIT_MAX_P : p > ORBIT_MAX_P ? ORBIT_MAX_P : p);
	a.h = (fixang)(a.h + dx * ORBIT_PER_DOT);
	a.b = 0;
	vm_angles_2_matrix(m, &a);
	pos = Drag.pivot;
	vm_vec_scale_add2(&pos, &m->rvec, lx);
	vm_vec_scale_add2(&pos, &m->uvec, ly);
	vm_vec_scale_add2(&pos, &m->fvec, lz);
	cam_move_to(&pos);
}

// Steps toward the wall under the mouse (or ahead), a quarter of the way each notch, or back as far
static void cam_zoom(int steps, int px, int py)
{
	vms_vector pos = ConsoleObject->pos, dir;
	fix step;

	if (px >= 0)
		cam_ray(px, py, &dir);
	else
		dir = ConsoleObject->orient.fvec;
	step = cam_hit(&dir) / 4;
	if (step < F1_0 * 2)
		step = F1_0 * 2;
	vm_vec_scale_add2(&pos, &dir, step * steps);
	cam_move_to(&pos);
	Drag.last = 0; // what's ahead is nearer now
}

// Cameras the viewer drops with the free camera, to jump back to: up to eight places and the ways they look, for this
// game's level only (a new game or level forgets them). The app shows them as chips where they are in the picture
// (watch_marks), and "cam go" puts the free camera there, from following a pilot too.
#define MAX_CAMS 8
static struct { fix game_id; int level; int used[MAX_CAMS]; vms_vector pos[MAX_CAMS]; vms_matrix orient[MAX_CAMS]; } Cams;

static void cams_check(void)
{
	if (Cams.game_id != Netgame.protocol.udp.GameID || Cams.level != Current_level_num)
	{
		memset(&Cams, 0, sizeof(Cams));
		Cams.game_id = Netgame.protocol.udp.GameID;
		Cams.level = Current_level_num;
	}
}

// The state's "cams": the dropped cameras' places in use
static void put_cams(ctl_buf *b)
{
	int i, first = 1;

	cams_check();
	put(b, ",\"cams\":[");
	for (i = 0; i < MAX_CAMS; i++)
		if (Cams.used[i])
		{
			putf(b, first ? "%d" : ",%d", i);
			first = 0;
		}
	put(b, "]");
}

// Drops a camera where the free camera is, in the first free place
static void cam_drop(void)
{
	int i;

	if (!free_camera())
		return;
	cams_check();
	for (i = 0; i < MAX_CAMS; i++)
		if (!Cams.used[i])
		{
			Cams.used[i] = 1;
			Cams.pos[i] = ConsoleObject->pos;
			Cams.orient[i] = ConsoleObject->orient;
			return;
		}
}

static void cam_go(int n)
{
	if (n < 0 || n >= MAX_CAMS || !Game_wind || !is_observer() || !ConsoleObject)
		return;
	cams_check();
	if (!Cams.used[n])
		return;
	if (is_observing_player())
		reset_obs();
	Look.p = Look.h = 0;
	cam_move_to(&Cams.pos[n]);
	ConsoleObject->orient = Cams.orient[n];
	Drag.last = 0;
}

// The auto camera ("auto 1"): the free camera keeps every pilot in the picture, a little in from its edges, mostly from
// outside the mine, where observers see in through the cutaway (as in orbit mode). A few times a second it looks for the
// best way to look at them: from each of a ring of ways around the pilots' middle, as far back as fits them all or
// further, until nothing the picture draws is between it and them. The best sees every pilot, from outside, from not
// too far, across the line between them (not one behind the other), from above, and near the way it looks now. It moves
// as little as it can: with the pilots far apart (not fighting) it holds its way of looking and only backs off or comes
// in to fit them; the nearer they come together, the more seeing them well counts, and the readier it is to swing round.
// Each frame it swings slowly around the pilots' middle toward its way, as far back as fits them, and looks at them,
// level. The viewer can still turn it round the pilots (orbit, or the mouse), pan it and zoom it: it keeps the way
// they turned it to while that way still shows every pilot, and keeps the pan and zoom while it's on. Flying the
// camera, going to a saved camera or following a pilot hands the camera back.
#define AUTO_EVERY (F1_0 / 4)
#define AUTO_FILL 0.72      // the pilots reach no further than this from the picture's middle toward its edges
// Every move starts gently and settles gently (a spring, critically damped); these are about the seconds it takes to
// get most (1 - 1/e) of the way
#define AUTO_SWING_S 2.0    // swinging round to a new way of looking
#define AUTO_BACK_S 1.2     // backing off further, or coming in, for a better view
#define AUTO_OUT_S 0.5      // backing off to fit pilots moving apart (quick, or they leave the picture)
// Coming in as they come together: it gathers speed (more, the nearer they are to each other), then settles into the
// new view very slowly
// (its speed: the way left times AUTO_IN_SLOW, a second, and times AUTO_IN_FAST more for each time as far as it's going
// that's left, which is most of it until near the end)
#define AUTO_IN_RAMP_S 0.15 // how quickly it gathers speed (slowing down, it doesn't wait)
#define AUTO_IN_FAST 2.5
#define AUTO_IN_CLOSE 4.0   // the fast part times this with the pilots fighting
#define AUTO_IN_SLOW 0.9    // settling in: most of what's left in about 1.1 seconds
#define AUTO_MID_S 0.35     // following the pilots' middle
// How far back it is only changes when it must: out when a pilot nears the edge of the picture, in when they're all
// well inside it, and each time with room to spare, so small moves of the pilots don't zoom it in and out
#define AUTO_ROOM 1.1      // backs off (or comes in) to this much further than just fits them
#define AUTO_EL_LOW 30.0   // how far above the pilots it looks from, in degrees: never lower
#define AUTO_EL_HIGH 75.0  // nor higher
#define AUTO_EL_BEST 45.0  // and best at this
#define AUTO_EL_COST 70.0  // what 30 degrees off it costs (a pilot out of sight costs 100)
#define AUTO_TIGHT 0.9      // comes in only once just fitting them is nearer than this much of where it is
#define AUTO_NEAREST 30.0   // never nearer the pilots' middle than this
#define AUTO_FARTHEST 900.0
#define AUTO_STAY 12.0      // how much better another way has to be to go there, with the pilots together
#define AUTO_HOLD 150.0     // and more, the further apart they are
#define AUTO_CLOSE 80.0     // pilots this near each other are fighting: the view counts fully
#define AUTO_APART 350.0    // this far apart, it doesn't: the camera holds still
#define AUTO_CALM (F1_0 * 3) // after a pilot dies or comes back somewhere else, for this long:
#define AUTO_CALM_S 1.5     // it follows the middle and backs off this slowly, and doesn't come in
#define AUTO_JUMP 60.0      // a pilot further than this from where they were a frame ago has come back somewhere else
#define AUTO_SETTLE (F1_0 * 3 / 4) // where a pilot is, only once they've been back (or there) this long: until then,
                            // and while they're dead, where they last were (a ship that comes back to life starts where it
                            // died until the next word of where it is: none of that in the picture)
#define AUTO_GONE (F1_0 * 15) // a dead pilot's last place counts no longer than this
#define AUTO_KEEP (F1_0 * 3) // the way the viewer turned it to, held this long whatever
#define AUTO_THEIRS 80.0    // and after, better than other ways by this much (less than a pilot out of sight)
#define AUTO_FAR_COST 70.0  // a way that has to be twice as far back as the nearest way to fit them scores this much less
static double Auto_fit_min;  // that nearest, this time round (auto_choose)
// How much further back than fits them it may go to see round walls: not at all (the markers show them through walls;
// backing off left them small in a sea of level)
static const double Auto_steps[] = { 1 };
static struct
{
	int on, have, level;
	fix64 chose, last;
	dvec back, mid, cur_back;  // the way it's going to look from, the middle it looks at, the way it looks from now
	double step, cur_step, dist; // how far back past fitting them, going and now; how far it is
	double need;                 // how much the view counts now, 0 (pilots far apart) to 1 (fighting)
	int theirs;                  // the way it looks from is the one the viewer turned it to
	fix64 turned;                // when they last did
	double zoom, off_r, off_u;   // the viewer's zoom (times as far back) and pan (across and up, times as far back)
	double goal;                 // how far back it's going (changed only when it must: AUTO_ROOM)
	double dist_v, step_v;       // how fast each is moving now (the springs)
	dvec mid_v, back_v;
	int rezoom;                  // the viewer zoomed: to the new distance now, past the room
	unsigned was;                // which pilots were in the picture a frame ago, and where
	dvec seen[MAX_PLAYERS];
	fix64 since[MAX_PLAYERS];    // when each came back (or jumped)
	unsigned held_has;           // whose last settled place it has, that place, their size, and when they went
	dvec held[MAX_PLAYERS];
	double held_size[MAX_PLAYERS];
	fix64 gone[MAX_PLAYERS];
	fix64 calm;                  // when one last died or came back somewhere else
	double calm_from;
	int in_range;                // the way it looks from has been between AUTO_EL_LOW and AUTO_EL_HIGH up (auto_elev)            // where it was going when the settling began (0: not settling)
} Auto;
// How much of the picture the app's panels cover from each side ("inset"), as parts of its width or height: the auto
// camera fits the pilots in the rest, and puts their middle in its middle. It glides there as a panel opens or closes.
#define AUTO_INSET_S 0.4
#define AUTO_INSET_MAX 0.45 // no side covers more than this (with both covered, at least a tenth is left)
enum { INSET_L, INSET_T, INSET_R, INSET_B };
static struct { double want[4], now[4], v[4]; } Inset;
// Each segment's middle and how far its corners reach, for this level: a way that passes further off misses it
static struct { int level, n; dvec mid[MAX_SEGMENTS]; double reach[MAX_SEGMENTS]; } Auto_segs;

static int auto_on(void)
{
	return Auto.on;
}

static dvec dadd(dvec a, dvec b)
{
	a.x += b.x;
	a.y += b.y;
	a.z += b.z;
	return a;
}

static dvec dscale(dvec a, double k)
{
	a.x *= k;
	a.y *= k;
	a.z *= k;
	return a;
}

static double dlen(dvec a)
{
	return sqrt(ddot(a, a));
}

static dvec dnorm(dvec a)
{
	double l = dlen(a);

	return l > 1e-9 ? dscale(a, 1 / l) : a;
}

static vms_vector vv(dvec a)
{
	vms_vector r;

	r.x = fl2f(a.x);
	r.y = fl2f(a.y);
	r.z = fl2f(a.z);
	return r;
}

// The pilots in the game and alive: where, how big, and in which segment
static int auto_ships(dvec *at, double *size, int *segs, int *who)
{
	int i, n = 0;

	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		object *o;

		if (i == Player_num || (Netgame.host_is_obs && i == 0) || Players[i].connected != CONNECT_PLAYING || Players[i].objnum < 0)
			continue;
		o = &Objects[Players[i].objnum];
		if (o->type != OBJ_PLAYER)
			continue;
		at[n] = dv(&o->pos);
		size[n] = f2fl(o->size);
		segs[n] = o->segnum;
		who[n] = i;
		n++;
	}
	return n;
}

// Whether the way from a (in segment seg) to b is clear of walls; where it stops if not, and the segment there
static int auto_ray(dvec a, int seg, dvec b, dvec *stop, int *stopseg)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p0 = vv(a), p1 = vv(b);
	int r;

	if (seg < 0)
		return 0;
	fq.p0 = &p0;
	fq.p1 = &p1;
	fq.startseg = seg;
	fq.rad = 0;
	fq.thisobjnum = ConsoleObject - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	r = find_vector_intersection(&fq, &hit);
	if (stop)
		*stop = dv(&hit.hit_pnt);
	if (stopseg)
		*stopseg = hit.hit_seg;
	return r == HIT_NONE;
}

static void auto_segs_check(void)
{
	int i, k;

	if (Auto_segs.level == Current_level_num && Auto_segs.n == Highest_segment_index + 1)
		return;
	Auto_segs.level = Current_level_num;
	Auto_segs.n = Highest_segment_index + 1;
	for (i = 0; i < Auto_segs.n; i++)
	{
		vms_vector m;
		double r = 0;

		compute_segment_center(&m, &Segments[i]);
		Auto_segs.mid[i] = dv(&m);
		for (k = 0; k < MAX_VERTICES_PER_SEGMENT; k++)
		{
			double d = dlen(dsub(dv(&Vertices[Segments[i].verts[k]]), Auto_segs.mid[i]));
			if (d > r)
				r = d;
		}
		Auto_segs.reach[i] = r + 0.5;
	}
}

// Whether the picture from o shows p: no surface it draws in between (the sides the cutaway draws, as cam_hit_outside
// finds them; from inside the mine, the same walls)
static int auto_sees(dvec o, dvec p)
{
	dvec d = dsub(p, o), v[4];
	double len = dlen(d), t;
	int i, s, k;

	if (len < 1)
		return 1;
	d = dscale(d, 1 / len);
	len -= 1; // not the ship's own segment's far side, just past it
	for (i = 0; i < Auto_segs.n; i++)
	{
		segment *seg = &Segments[i];
		dvec c = Auto_segs.mid[i], close;

		// Quickly: a segment the way passes well off
		t = ddot(dsub(c, o), d);
		t = t < 0 ? 0 : t > len ? len : t;
		close = dadd(o, dscale(d, t));
		if (dlen(dsub(c, close)) > Auto_segs.reach[i])
			continue;
		for (s = 0; s < MAX_SIDES_PER_SEGMENT; s++)
		{
			double t1, t2;

			if (IS_CHILD(seg->children[s]) &&
			    (seg->sides[s].wall_num < 0 || Walls[seg->sides[s].wall_num].type == WALL_OPEN))
				continue;
			for (k = 0; k < 4; k++)
				v[k] = dv(&Vertices[seg->verts[(int)Side_to_verts[s][k]]]);
			if (seg->sides[s].type == SIDE_IS_TRI_13)
			{
				t1 = ray_tri(o, d, v[0], v[1], v[3], c);
				t2 = ray_tri(o, d, v[1], v[2], v[3], c);
			}
			else
			{
				t1 = ray_tri(o, d, v[0], v[1], v[2], c);
				t2 = ray_tri(o, d, v[0], v[2], v[3], c);
			}
			if ((t1 > 0 && t1 < len) || (t2 > 0 && t2 < len))
				return 0;
		}
	}
	return 1;
}

// Whether a point is clear of the mine: in no segment's reach
static int auto_outside(dvec q)
{
	int i;

	for (i = 0; i < Auto_segs.n; i++)
		if (dlen(dsub(q, Auto_segs.mid[i])) < Auto_segs.reach[i])
			return 0;
	return 1;
}

// The camera's way across and up, looking at the middle from back that way: level, the mine's up (+y) up
static void auto_basis(dvec back, dvec *r, dvec *u)
{
	dvec up = { 0, 1, 0 }, f = dscale(back, -1);

	*r = dnorm(dcross(up, f));
	*u = dcross(f, *r);
}

// How wide the picture is, as tangents of half its angles across and up (as g3_point_2_vec works it out)
static void auto_tans(double *tx, double *ty)
{
	*tx = Matrix_scale.x > 0 ? f2fl(Matrix_scale.z) / f2fl(Matrix_scale.x) : 1;
	*ty = Matrix_scale.y > 0 ? f2fl(Matrix_scale.z) / f2fl(Matrix_scale.y) : 0.75;
}

// The part of the picture the panels leave: its middle (-1 to 1, right and up) and half its width and height (0 to 1)
static void auto_open(double *cx, double *cy, double *hw, double *hh)
{
	*cx = Inset.now[INSET_L] - Inset.now[INSET_R];
	*cy = Inset.now[INSET_B] - Inset.now[INSET_T];
	*hw = 1 - Inset.now[INSET_L] - Inset.now[INSET_R];
	*hh = 1 - Inset.now[INSET_T] - Inset.now[INSET_B];
}

// How far back from the middle, that way, fits every pilot in the part of the picture the panels leave, the camera
// moved across with what it looks at (auto_frame) so the middle shows in that part's middle
static double auto_fit(dvec back, const dvec *at, const double *size, int n, dvec mid)
{
	dvec r, u, f = dscale(back, -1);
	double tx, ty, cx, cy, hw, hh, need = AUTO_NEAREST;
	int i;

	auto_basis(back, &r, &u);
	auto_tans(&tx, &ty);
	auto_open(&cx, &cy, &hw, &hh);
	// A pilot o across from the middle (z further on), the camera d back, shows at (o + c d) / (d + z) across as a
	// tangent, c where the middle shows. Between lo and hi, w either side of c, takes d at least (o - hi z) / w and
	// (lo z - o) / w; the same up; each with the ship's size round it. (With nothing covered: |o| / w - z, as before.)
	for (i = 0; i < n; i++)
	{
		dvec o = dsub(at[i], mid);
		double ox = ddot(o, r), oy = ddot(o, u), sz = size[i] * 2, z = ddot(o, f), d;
		double wx = tx * hw * AUTO_FILL, wy = ty * hh * AUTO_FILL; // half the open part, as tangents
		double hix = cx * tx + wx, lox = cx * tx - wx, hiy = cy * ty + wy, loy = cy * ty - wy;

		d = (ox + sz - hix * z) / wx;
		if (d > need)
			need = d;
		d = (lox * z - ox + sz) / wx;
		if (d > need)
			need = d;
		d = (oy + sz - hiy * z) / wy;
		if (d > need)
			need = d;
		d = (loy * z - oy + sz) / wy;
		if (d > need)
			need = d;
	}
	return need > AUTO_FARTHEST ? AUTO_FARTHEST : need;
}

// How good looking from back that way is, and how much further back than fitting the pilots it goes to see them
static double auto_score(dvec back, const dvec *at, const double *size, int n, dvec mid, dvec axis, int have_axis,
                         double *step)
{
	double fit = auto_fit(back, at, size, n, mid), score = 0, elev, best = -1e30;
	int s, i, seen, steps = (int)(sizeof(Auto_steps) / sizeof(Auto_steps[0]));

	// Apart, no backing off to see round things: just far enough to fit them
	if (Auto.need < 0.35)
		steps = 1;
	for (s = 0; s < steps; s++)
	{
		double d = fit * Auto_steps[s], sc;
		dvec q;

		if (d > AUTO_FARTHEST)
			d = AUTO_FARTHEST;
		q = dadd(mid, dscale(back, d));
		for (i = seen = 0; i < n; i++)
			if (auto_sees(q, at[i]))
				seen++;
		sc = 100 * seen - 6 * s + (auto_outside(q) ? 10 : 0);
		if (sc > best)
		{
			best = sc;
			*step = Auto_steps[s];
		}
		if (seen == n)
			break; // no need to go further back
	}
	// What makes a view good counts as much as the view does now; moving the camera always costs
	score = Auto.need * best;
	if (have_axis)
		score -= Auto.need * 30 * fabs(ddot(back, axis));
	elev = asin(back.y < -1 ? -1 : back.y > 1 ? 1 : back.y) * 57.29578;
	// About 45 degrees up, unless another angle sees what this one doesn't: steeper, turning looks like spinning
	score -= AUTO_EL_COST * fabs(elev - AUTO_EL_BEST) / 30;
	score -= 40 * (1 - ddot(back, Auto.cur_back)) / 2;
	// Pilots one behind the other, seen end on, only fit from far back: side on, they're nearer and bigger
	if (Auto_fit_min > 0 && fit > Auto_fit_min)
		score -= AUTO_FAR_COST * log(fit / Auto_fit_min) / log(2.0);
	return score;
}

// The way back from the pilots, kept between AUTO_EL_LOW and AUTO_EL_HIGH above them (never level with them or from
// under the floor)
static dvec auto_elev(dvec back)
{
	double el = asin(back.y < -1 ? -1 : back.y > 1 ? 1 : back.y), h = sqrt(back.x * back.x + back.z * back.z);
	double lo = AUTO_EL_LOW / 57.29578, hi = AUTO_EL_HIGH / 57.29578;

	if (el >= lo && el <= hi)
		return back;
	el = el < lo ? lo : hi;
	if (h < 1e-6)
	{
		back.x = 0;
		back.z = 1;
		h = 1;
	}
	back.x = back.x / h * cos(el);
	back.z = back.z / h * cos(el);
	back.y = sin(el);
	return back;
}

static void auto_choose(const dvec *at, const double *size, int n, dvec mid)
{
	static const double elevs[] = { 30, 45, 60, 75 }; // AUTO_EL_LOW to AUTO_EL_HIGH
	dvec axis = { 0, 0, 0 }, back;
	double best = -1e30, score, spread = 0, step;
	int have_axis = 0, i, j, e, h;

	auto_segs_check();
	for (i = 0; i < n; i++)
		for (j = i + 1; j < n; j++)
		{
			dvec d = dsub(at[j], at[i]);
			double l = dlen(d);

			if (l > spread && l > 1)
			{
				spread = l;
				axis = dscale(d, 1 / l);
				have_axis = 1;
			}
		}
	Auto.need = n < 2 ? 0 : spread <= AUTO_CLOSE ? 1 : spread >= AUTO_APART ? 0 : (AUTO_APART - spread) / (AUTO_APART - AUTO_CLOSE);
	Auto_fit_min = 0;
	for (e = 0; e < (int)(sizeof(elevs) / sizeof(elevs[0])); e++)
		for (h = 0; h < 12; h++)
		{
			double el = elevs[e] / 57.29578, hd = (h * 30 + (e & 1) * 15) / 57.29578, fit;

			back.x = cos(el) * sin(hd);
			back.y = sin(el);
			back.z = cos(el) * cos(hd);
			fit = auto_fit(back, at, size, n, mid);
			if (!Auto_fit_min || fit < Auto_fit_min)
				Auto_fit_min = fit;
		}
	// The way it's going now gets a head start, so it doesn't swing between two ways about as good, and with the
	// pilots apart, it stays
	if (Auto.have)
	{
		fix64 now = timer_query();

		best = auto_score(Auto.back, at, size, n, mid, axis, have_axis, &Auto.step) + AUTO_STAY + AUTO_HOLD * (1 - Auto.need);
		if (Auto.theirs && now >= Auto.turned && now - Auto.turned < AUTO_KEEP)
			return; // just turned there by the viewer
		if (Auto.theirs)
			best += AUTO_THEIRS;
	}
	for (e = 0; e < (int)(sizeof(elevs) / sizeof(elevs[0])); e++)
		for (h = 0; h < 12; h++)
		{
			double el = elevs[e] / 57.29578, hd = (h * 30 + (e & 1) * 15) / 57.29578;

			back.x = cos(el) * sin(hd);
			back.y = sin(el);
			back.z = cos(el) * cos(hd);
			score = auto_score(back, at, size, n, mid, axis, have_axis, &step);
			if (score > best)
			{
				best = score;
				Auto.back = back;
				Auto.step = step;
				Auto.theirs = 0;
			}
		}
	Auto.have = 1;
}

static double dmax(double a, double b)
{
	return a > b ? a : b;
}

// One step of a critically damped spring from x (moving at *v) toward to: it starts off gently, never overshoots and
// settles gently; tau is about the seconds to get most of the way
static double auto_spring(double x, double *v, double to, double tau, double dt)
{
	double w = 2.15 / tau, d = x - to, e = exp(-w * dt), t = (*v + w * d) * dt;

	*v = (*v - w * t) * e;
	return to + (d + t) * e;
}

static dvec auto_spring_v(dvec x, dvec *v, dvec to, double tau, double dt)
{
	x.x = auto_spring(x.x, &v->x, to.x, tau, dt);
	x.y = auto_spring(x.y, &v->y, to.y, tau, dt);
	x.z = auto_spring(x.z, &v->z, to.z, tau, dt);
	return x;
}

static void auto_frame(void)
{
	dvec at[MAX_PLAYERS], mid = { 0, 0, 0 }, pos, fwd, b, look;
	double size[MAX_PLAYERS], dt, want;
	int segs[MAX_PLAYERS], who[MAX_PLAYERS], n, i;
	unsigned is = 0;
	double mid_s, out_s;
	int calm;
	fix64 now = timer_query();
	vms_vector p, f, up = { 0, F1_0, 0 };

	if (!Auto.on)
		return;
	if (Game_wind && is_observer() && is_observing_player())
	{
		Auto.on = 0; // following a pilot now
		return;
	}
	if (!free_camera())
		return;
	dt = Auto.last && now > Auto.last ? f2fl(now - Auto.last) : 0;
	if (dt > 0.25)
		dt = 0.25;
	// Toward what the panels cover now: gliding, unless it's only just come on (then there already)
	for (i = 0; i < 4; i++)
	{
		if (!Auto.last)
		{
			Inset.now[i] = Inset.want[i];
			Inset.v[i] = 0;
		}
		else
			Inset.now[i] = auto_spring(Inset.now[i], &Inset.v[i], Inset.want[i], AUTO_INSET_S, dt);
	}
	Auto.last = now;
	if (Auto.level != Current_level_num)
	{
		Auto.level = Current_level_num;
		Auto.have = 0;
	}
	n = auto_ships(at, size, segs, who);
	// A pilot gone (dead) or back somewhere else (respawned): no sudden swing or zoom. While they're dead, and for a
	// moment once they're back, the camera keeps to where they last were; then it goes over to where they are now.
	for (i = 0; i < n; i++)
	{
		int w = who[i];

		is |= 1u << w;
		if (!(Auto.was & (1u << w)) || dlen(dsub(at[i], Auto.seen[w])) > AUTO_JUMP)
		{
			if (Auto.have)
				Auto.calm = now;
			Auto.since[w] = (Auto.held_has & (1u << w)) ? now : 0; // never seen before: no last place to keep to
		}
		Auto.seen[w] = at[i];
		if (now - Auto.since[w] >= AUTO_SETTLE || now < Auto.since[w])
		{
			Auto.held[w] = at[i];
			Auto.held_size[w] = size[i];
			Auto.held_has |= 1u << w;
		}
		else
		{
			at[i] = Auto.held[w];
			size[i] = Auto.held_size[w];
		}
	}
	for (i = 0; i < MAX_PLAYERS; i++)
	{
		unsigned bit = 1u << i;

		if (Auto.was & ~is & bit)
		{
			if (Auto.have)
				Auto.calm = now;
			Auto.gone[i] = now;
		}
		// Dead (or not there): where they were, for a while
		if (!(is & bit) && (Auto.held_has & bit))
		{
			if (now - Auto.gone[i] > AUTO_GONE || now < Auto.gone[i] || i >= N_players || Players[i].connected != CONNECT_PLAYING)
				Auto.held_has &= ~bit;
			else if (n < MAX_PLAYERS)
			{
				at[n] = Auto.held[i];
				size[n] = Auto.held_size[i];
				segs[n] = -1;
				who[n] = i;
				n++;
			}
		}
	}
	Auto.was = is;
	if (!n)
		return;
	calm = Auto.calm && now >= Auto.calm && now - Auto.calm < AUTO_CALM;
	if (calm)
		mid_s = out_s = AUTO_CALM_S;
	else
		mid_s = AUTO_MID_S, out_s = AUTO_OUT_S;
	for (i = 0; i < n; i++)
		mid = dadd(mid, at[i]);
	mid = dscale(mid, 1.0 / n);
	if (!Auto.have)
	{
		// From where the camera is now
		pos = dv(&ConsoleObject->pos);
		Auto.mid = mid;
		Auto.cur_back = dnorm(dsub(pos, mid));
		if (dlen(dsub(pos, mid)) < 1)
			Auto.cur_back.y = 1;
		Auto.dist = Auto.goal = dlen(dsub(pos, mid));
		Auto.cur_step = 1;
		Auto.dist_v = Auto.step_v = 0;
		Auto.mid_v.x = Auto.mid_v.y = Auto.mid_v.z = 0;
		Auto.back_v = Auto.mid_v;
	}
	// A new way of looking a few times a second (after a death too: a pilot back at the far end is better seen from
	// the side, nearer, than end on from far back)
	if (!Auto.have || now - Auto.chose >= AUTO_EVERY || now < Auto.chose)
	{
		auto_choose(at, size, n, mid);
		Auto.chose = now;
	}

	Auto.mid = auto_spring_v(Auto.mid, &Auto.mid_v, mid, mid_s, dt);
	// Around the middle toward the new way (not through it: from right behind, round the side)
	b = Auto.back;
	if (ddot(Auto.back, Auto.cur_back) < -0.8)
	{
		b.x = Auto.cur_back.z;
		b.y = Auto.cur_back.y;
		b.z = -Auto.cur_back.x;
		b = auto_elev(dnorm(b));
	}
	// Kept between AUTO_EL_LOW and AUTO_EL_HIGH up (swinging between two ways it would go over the top), once it's
	// there: from where the free camera was when the auto camera came on, it gets there first, without a snap
	Auto.cur_back = dnorm(auto_spring_v(Auto.cur_back, &Auto.back_v, b, AUTO_SWING_S, dt));
	{
		double el = asin(Auto.cur_back.y < -1 ? -1 : Auto.cur_back.y > 1 ? 1 : Auto.cur_back.y) * 57.29578;

		if (el >= AUTO_EL_LOW && el <= AUTO_EL_HIGH)
			Auto.in_range = 1;
		else if (Auto.in_range)
			Auto.cur_back = auto_elev(Auto.cur_back);
	}
	Auto.cur_step = auto_spring(Auto.cur_step, &Auto.step_v, Auto.step, AUTO_BACK_S, dt);
	// As far back as fits them now, that way; only changing where it's going when it must, and then with room
	// (the viewer's zoom in goes no nearer than just fitting them, with the room around: never cutting a pilot off)
	want = auto_fit(Auto.cur_back, at, size, n, Auto.mid) * dmax(Auto.cur_step * Auto.zoom, 1 / AUTO_ROOM);
	if (calm)
	{
		// Settling after a death: to the framing of where they are now, as it changes (nothing kept from a moment's
		// odd place), but not in past where it was when it began
		if (!Auto.calm_from)
			Auto.calm_from = Auto.goal;
		Auto.goal = dmax(want * AUTO_ROOM, Auto.calm_from);
	}
	else
	{
		Auto.calm_from = 0;
		if (Auto.rezoom || want > Auto.goal || want * AUTO_ROOM < Auto.goal * AUTO_TIGHT)
			Auto.goal = want * AUTO_ROOM;
	}
	Auto.rezoom = 0;
	if (Auto.goal > AUTO_FARTHEST)
		Auto.goal = AUTO_FARTHEST;
	if (Auto.goal < AUTO_NEAREST)
		Auto.goal = AUTO_NEAREST;
	if (Auto.goal >= Auto.dist)
		Auto.dist = auto_spring(Auto.dist, &Auto.dist_v, Auto.goal, out_s, dt);
	else
	{
		double left = Auto.dist - Auto.goal;
		double v = -left * (AUTO_IN_SLOW + AUTO_IN_FAST * pow(AUTO_IN_CLOSE, Auto.need) * left / Auto.goal);

		if (Auto.dist_v > 0)
			Auto.dist_v = 0; // was backing off: no backing off further first
		if (v > Auto.dist_v)
			Auto.dist_v = v; // slowing down
		else
			Auto.dist_v += (v - Auto.dist_v) * (dt > 0 ? 1 - exp(-dt / AUTO_IN_RAMP_S) : 0);
		Auto.dist += Auto.dist_v * dt;
		if (Auto.dist < Auto.goal)
		{
			Auto.dist = Auto.goal;
			Auto.dist_v = 0;
		}
	}

	// Panned: the camera and what it looks at moved across together; by the viewer, and so the middle shows in the
	// middle of what the panels leave (auto_fit)
	{
		dvec r = dv(&ConsoleObject->orient.rvec), u = dv(&ConsoleObject->orient.uvec);
		double tx, ty, cx, cy, hw, hh;

		auto_tans(&tx, &ty);
		auto_open(&cx, &cy, &hw, &hh);
		look = dadd(Auto.mid, dadd(dscale(r, (Auto.off_r - cx * tx) * Auto.dist),
		                           dscale(u, (Auto.off_u - cy * ty) * Auto.dist)));
	}
	pos = dadd(look, dscale(Auto.cur_back, Auto.dist));
	p = vv(pos);
	cam_move_to(&p);
	fwd = dsub(look, pos);
	if (dlen(fwd) > 1)
	{
		f = vv(fwd);
		vm_vector_2_matrix(&ConsoleObject->orient, &f, &up, NULL);
	}
}

static void auto_set(int on)
{
	if (on && Game_wind && is_observer() && ConsoleObject)
	{
		if (is_observing_player())
			reset_obs();
		Look.p = Look.h = 0;
		Auto.on = 1;
		Auto.have = 0;
		Auto.in_range = 0;
		Auto.last = 0;
		Auto.theirs = 0;
		Auto.zoom = 1;
		Auto.off_r = Auto.off_u = 0;
	}
	else
		Auto.on = 0;
}

// The viewer turning the auto camera round the pilots: across turns it about the mine's up, up and down over the top or
// under, as orbiting does; where it ends up is its way of looking from, now
static void auto_turn(int dx, int dy)
{
	double per = ORBIT_PER_DOT * 6.2831853 / 65536, lo = AUTO_EL_LOW / 57.29578, hi = AUTO_EL_HIGH / 57.29578;
	double el = asin(Auto.cur_back.y < -1 ? -1 : Auto.cur_back.y > 1 ? 1 : Auto.cur_back.y);
	double hd = atan2(Auto.cur_back.x, Auto.cur_back.z);

	if (!Auto.have)
		return;
	hd += dx * per;
	el += dy * per;
	el = el < lo ? lo : el > hi ? hi : el;
	Auto.cur_back.x = cos(el) * sin(hd);
	Auto.cur_back.y = sin(el);
	Auto.cur_back.z = cos(el) * cos(hd);
	Auto.back = Auto.cur_back;
	Auto.back_v.x = Auto.back_v.y = Auto.back_v.z = 0;
	Auto.theirs = 1;
	Auto.turned = timer_query();
}

// Panning it: what's in the middle of the picture moves across with the drag, as panning does
static void auto_pan(int dx, int dy)
{
	double per_x = Canv_w2 > 0 ? f2fl(Matrix_scale.z) / f2fl(Matrix_scale.x) / Canv_w2 : 0;
	double per_y = Canv_h2 > 0 ? f2fl(Matrix_scale.z) / f2fl(Matrix_scale.y) / Canv_h2 : 0;

	Auto.off_r -= per_x * dx;
	Auto.off_u += per_y * dy;
	Auto.off_r = Auto.off_r < -0.5 ? -0.5 : Auto.off_r > 0.5 ? 0.5 : Auto.off_r;
	Auto.off_u = Auto.off_u < -0.5 ? -0.5 : Auto.off_u > 0.5 ? 0.5 : Auto.off_u;
}

// Zooming it: nearer or further back than fits the pilots; all the way in, just fitting them (no further, so that
// zooming out again starts straight away)
static void auto_zoom(int steps)
{
	double nearest = Auto.cur_step > 0 ? 1 / (AUTO_ROOM * Auto.cur_step) : 0.3;

	Auto.zoom *= pow(0.85, steps);
	Auto.zoom = Auto.zoom < nearest ? nearest : Auto.zoom > 3 ? 3 : Auto.zoom;
	Auto.rezoom = 1;
}

// For testing (-autopilot): the pilot's ship flies itself. Mostly it hunts: it takes the way through the mine to the
// nearest pilot, again as they move; now and then it goes off exploring somewhere far away instead. Once it sees a
// pilot within reach it closes in, circles and fires. It looks ahead for walls (as wide as the ship) and turns off
// them, cuts corners only where the ship fits, slows for sharp turns, backs out when it's stuck, and comes back after
// dying. Once the reactor's gone (blown, or a pilot reached the kill goal, which blows it) it stops fighting and goes
// straight for the exit. It steers by turning the ship and thrusting (Controls), so the game sends it on like any
// pilot's.
#define AP_MAX 300
#define AP_SEE 250.0
#define AP_FEEL 22.0 // how far ahead it looks for walls
#define AP_PICKUP 160.0 // how far off a powerup in sight it goes for
#define AP_SKIP 8 // powerups it flew into and left (it couldn't use them), passed over a while
#define AP_MEGA_NEAR 60.0 // no nearer a pilot than this for a mega missile (its blast)
static struct
{
	int path[AP_MAX], n, at, side, goal, hunting, exiting;
	double best;
	fix64 progress, dead_since, strafe, routed, backing, missile;
	int loot, loot_sig, skip[AP_SKIP], skip_sig[AP_SKIP], next_skip;
	fix64 loot_close, skip_until[AP_SKIP];
} Ap;

static int ap_skipped(int objnum, int sig, fix64 now)
{
	int i;

	for (i = 0; i < AP_SKIP; i++)
		if (Ap.skip[i] == objnum && Ap.skip_sig[i] == sig && now < Ap.skip_until[i])
			return 1;
	return 0;
}

static fix64 Ap_seen[MAX_SEGMENTS]; // when the ship was last in each segment, for exploring somewhere new

// Whether the ship can fly through: open, or a door it can open (not locked; with a key, one it has: in anarchy, all)
static int ap_passable(segment *seg, int side)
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

// The way through the mine from one segment to another, as the segments after the first; to the nearest it can reach
// when there isn't one
static void ap_route(int from, int to)
{
	static short parent[MAX_SEGMENTS], queue[MAX_SEGMENTS], back[MAX_SEGMENTS];
	int head = 0, tail = 0, s, side, n = 0, i;

	Ap.n = Ap.at = 0;
	Ap.goal = to;
	Ap.routed = timer_query();
	if (from < 0 || to < 0 || from == to)
		return;
	for (i = 0; i <= Highest_segment_index; i++)
		parent[i] = -1;
	parent[from] = (short)from;
	queue[tail++] = (short)from;
	while (head < tail && parent[to] < 0)
	{
		s = queue[head++];
		for (side = 0; side < MAX_SIDES_PER_SEGMENT; side++)
		{
			int c = Segments[s].children[side];

			if (!IS_CHILD(c) || parent[c] >= 0 || !ap_passable(&Segments[s], side))
				continue;
			parent[c] = (short)s;
			queue[tail++] = (short)c;
		}
	}
	if (parent[to] < 0)
	{
		// Out of reach (behind a locked door, say): as near to it as it can get
		vms_vector c;
		dvec goal;
		double best = 1e30, d;

		compute_segment_center(&c, &Segments[to]);
		goal = dv(&c);
		for (i = 0; i < tail; i++)
		{
			compute_segment_center(&c, &Segments[queue[i]]);
			d = dlen(dsub(dv(&c), goal));
			if (d < best)
			{
				best = d;
				to = queue[i];
			}
		}
		Ap.goal = to;
		if (to == from)
			return;
	}
	for (s = to; s != from && n < MAX_SEGMENTS; s = parent[s])
		back[n++] = (short)s;
	for (i = 0; i < n && i < AP_MAX; i++)
		Ap.path[i] = back[n - 1 - i];
	Ap.n = i;
	Ap.best = 1e30;
	Ap.progress = Ap.routed;
}

static dvec ap_point(int n)
{
	vms_vector c;

	compute_segment_center(&c, &Segments[Ap.path[n]]);
	return dv(&c);
}

// Whether the ship fits along the way from where it is to b; if not, how far it gets and the wall's facing there (none
// for a door it can open: it opens as the ship flies into it)
static int ap_fits(object *me, dvec b, double *how_far, dvec *wall)
{
	fvi_query fq;
	fvi_info hit;
	vms_vector p1 = vv(b);
	int r;

	fq.p0 = &me->pos;
	fq.p1 = &p1;
	fq.startseg = me->segnum;
	fq.rad = me->size;
	fq.thisobjnum = me - Objects;
	fq.ignore_obj_list = NULL;
	fq.flags = 0;
	r = find_vector_intersection(&fq, &hit);
	if (how_far)
		*how_far = f2fl(vm_vec_dist(&hit.hit_pnt, &me->pos));
	if (wall)
	{
		*wall = dv(&hit.hit_wallnorm);
		if (r == HIT_WALL && hit.hit_seg >= 0 && hit.hit_side >= 0 && IS_CHILD(Segments[hit.hit_seg].children[hit.hit_side]) &&
		    ap_passable(&Segments[hit.hit_seg], hit.hit_side))
			wall->x = wall->y = wall->z = 0;
	}
	return r == HIT_NONE;
}

// Time to leave: the reactor's gone, or a pilot has reached the kill goal (which blows it, multi.c)
static int ap_leaving(void)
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
static int ap_exit(int *side)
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

// Somewhere to explore: of a few segments picked at random, far off and not been to lately (a minute ago counts as never)
static int ap_far_segment(dvec pos)
{
	int i, best = -1;
	double far_off = -1;
	fix64 now = timer_query();

	for (i = 0; i < 16; i++)
	{
		int s = rand() % (Highest_segment_index + 1);
		vms_vector c;
		double d, age;

		compute_segment_center(&c, &Segments[s]);
		age = Ap_seen[s] && now > Ap_seen[s] ? f2fl((fix)min(now - Ap_seen[s], (fix64)F1_0 * 60)) / 60 : 1;
		d = dlen(dsub(dv(&c), pos)) * (0.25 + age);
		if (d > far_off)
		{
			far_off = d;
			best = s;
		}
	}
	return best;
}

// For testing (-autohost, -autojoin): host a game (the pilot's saved settings, the -automission or last mission) or
// join one, with nothing to press. At the start, and from the main menu each time a game has ended (menu.c).
// A test bot's pilot (-autohost, -autojoin with -pilot): one not made yet is made with the game's defaults, as -watch
// and -join do. Left to the main menu, a new one had no settings (its frame-rate cap 0: calc_frame_time divided by it).
void watch_auto_pilot(void)
{
	if ((GameArg.MplAutohost || GameArg.MplAutojoin) && !GameArg.MplWatch && !GameArg.MplJoin)
		watch_pilot();
}

void watch_auto_start(void)
{
	if (GameArg.MplAutohost)
	{
		multi_protocol = MULTI_PROTO_UDP;
		select_mission_auto(1, net_udp_setup_game);
	}
	else if (GameArg.MplAutojoin)
	{
		multi_protocol = MULTI_PROTO_UDP;
		net_udp_manual_join_game();
	}
}

void watch_press_enter(void)
{
	SDL_Event e;

	memset(&e, 0, sizeof(e));
	e.type = SDL_KEYDOWN;
	e.key.state = SDL_PRESSED;
	e.key.keysym.sym = SDLK_RETURN;
	SDL_PushEvent(&e);
	e.type = SDL_KEYUP;
	e.key.state = SDL_RELEASED;
	SDL_PushEvent(&e);
}

void watch_autopilot(void)
{
	object *me = ConsoleObject, *foe = NULL, *prey = NULL;
	fix64 now = timer_query();
	dvec pos, aim, dir, f, nf, wall;
	double best = AP_SEE, nearest = 1e30, d, z, k, ahead, thrust;
	vms_vector v, up;
	dvec aim_loot = { 0, 0, 0 };
	int i, have_loot = 0, exit_side = 0, exit_seg = -1, leaving;

	if (GameArg.MplBot)
	{
		bot_frame(); // a computer opponent, not the test autopilot (bot.c)
		return;
	}

	if (!(Game_mode & GM_MULTI) || is_observer() || !me)
		return;
	if (Player_is_dead)
	{
		// Back in a couple of seconds
		if (!Ap.dead_since)
			Ap.dead_since = now;
		if (Player_exploded && now - Ap.dead_since > F1_0 * 2)
			Death_sequence_aborted = 1;
		Ap.n = Ap.at = 0;
		return;
	}
	Ap.dead_since = 0;
	if (me->segnum >= 0 && me->segnum < MAX_SEGMENTS)
		Ap_seen[me->segnum] = now;
	if (me->type != OBJ_PLAYER)
		return;
	pos = dv(&me->pos);
	leaving = ap_leaving() && (exit_seg = ap_exit(&exit_side)) >= 0;
	if (!leaving)
		Ap.exiting = 0;

	// Someone to fight: the nearest pilot in sight; and someone to hunt: the nearest anywhere
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		object *o;

		if (i == Player_num || (Netgame.host_is_obs && i == 0) || Players[i].connected != CONNECT_PLAYING || Players[i].objnum < 0)
			continue;
		o = &Objects[Players[i].objnum];
		if (o->type != OBJ_PLAYER)
			continue;
		d = dlen(dsub(dv(&o->pos), pos));
		if (d < nearest)
		{
			nearest = d;
			prey = o;
		}
		if (!leaving && d < best && auto_ray(pos, me->segnum, dv(&o->pos), NULL, NULL))
		{
			best = d;
			foe = o;
		}
	}

	Controls.heading_time = Controls.pitch_time = Controls.bank_time = 0;
	Controls.vertical_thrust_time = Controls.sideways_thrust_time = 0;
	Controls.fire_primary_state = 0;
	Controls.fire_secondary_state = 0;

	// Something to pick up, with nobody to fight: the nearest powerup in sight, not far. One it has been at for a
	// second and is still there, it couldn't use (full up): passed over for half a minute. Not while leaving.
	if (!foe && !leaving)
	{
		object *loot = NULL;
		double near_loot = AP_PICKUP;

		for (i = 0; i <= Highest_object_index; i++)
		{
			object *o = &Objects[i];

			if (o->type != OBJ_POWERUP || ap_skipped(i, o->signature, now))
				continue;
			d = dlen(dsub(dv(&o->pos), pos));
			if (d < near_loot && auto_ray(pos, me->segnum, dv(&o->pos), NULL, NULL))
			{
				near_loot = d;
				loot = o;
			}
		}
		if (loot)
		{
			int n = (int)(loot - Objects);

			if (n != Ap.loot || loot->signature != Ap.loot_sig)
			{
				Ap.loot = n;
				Ap.loot_sig = loot->signature;
				Ap.loot_close = 0;
			}
			if (near_loot < 12)
			{
				if (!Ap.loot_close)
					Ap.loot_close = now;
				else if (now - Ap.loot_close > F1_0)
				{
					Ap.skip[Ap.next_skip] = n;
					Ap.skip_sig[Ap.next_skip] = loot->signature;
					Ap.skip_until[Ap.next_skip] = now + F1_0 * 30;
					Ap.next_skip = (Ap.next_skip + 1) % AP_SKIP;
					loot = NULL;
				}
			}
		}
		if (loot)
		{
			aim_loot = dv(&loot->pos);
			have_loot = 1;
		}
	}

	// Stuck: back out for a moment, then a new way
	if (Ap.backing && now < Ap.backing)
	{
		Controls.forward_thrust_time = -FrameTime;
		Controls.sideways_thrust_time = Ap.side * FrameTime / 2;
		return;
	}
	Ap.backing = 0;

	if (foe)
	{
		aim = dv(&foe->pos);
		Ap.n = Ap.at = 0;
	}
	else if (have_loot)
	{
		// Straight to it (it's in sight); the way on is found again after
		aim = aim_loot;
		Ap.n = Ap.at = 0;
	}
	else if (leaving && me->segnum == exit_seg)
	{
		// In the exit's segment: on through the exit
		vms_vector c, sc;

		compute_segment_center(&c, &Segments[exit_seg]);
		compute_center_point_on_side(&sc, &Segments[exit_seg], exit_side);
		aim = dadd(dv(&sc), dscale(dnorm(dsub(dv(&sc), dv(&c))), 20));
		Ap.n = Ap.at = 0;
	}
	else
	{
		// Leaving: the way to the exit, found once (and again after backing out of a corner)
		if (leaving && (Ap.at >= Ap.n || !Ap.exiting))
		{
			Ap.hunting = 0;
			Ap.exiting = 1;
			ap_route(me->segnum, exit_seg);
		}
		// A new way: to the pilot it's hunting (again every couple of seconds, as they move), or when that's done,
		// mostly hunting, sometimes off exploring
		else if (Ap.at >= Ap.n || (Ap.hunting && prey && prey->segnum != Ap.goal && now - Ap.routed > F1_0 * 2))
		{
			if (Ap.at >= Ap.n)
				Ap.hunting = prey && rand() % 4 != 0;
			ap_route(me->segnum, Ap.hunting && prey ? prey->segnum : ap_far_segment(pos));
		}
		if (Ap.at >= Ap.n)
		{
			Ap.hunting = 0; // nowhere to go that way: explore next frame
			return;
		}
		// Cutting corners: on to the next point as soon as the ship fits straight there
		if (Ap.at + 1 < Ap.n && ap_fits(me, ap_point(Ap.at + 1), NULL, NULL))
		{
			Ap.at++;
			Ap.best = 1e30;
		}
		aim = ap_point(Ap.at);
		d = dlen(dsub(aim, pos));
		if (d < 10 && Ap.at < Ap.n)
		{
			Ap.at++;
			Ap.best = 1e30;
			if (Ap.at < Ap.n)
				aim = ap_point(Ap.at);
		}
		// Getting nowhere: back out, then a new way
		if (d < Ap.best - 3)
		{
			Ap.best = d;
			Ap.progress = now;
		}
		else if (now - Ap.progress > F1_0 * 2)
		{
			Ap.backing = now + F1_0 / 2;
			Ap.side = (rand() & 1) ? 1 : -1;
			Ap.n = Ap.at = 0;
			return;
		}
	}

	// The way to go, turned off any wall just ahead (by its facing), more the nearer it is
	dir = dnorm(dsub(aim, pos));
	thrust = 1;
	if (!ap_fits(me, dadd(pos, dscale(dir, AP_FEEL)), &ahead, &wall) && dlen(wall) > 0.5)
	{
		dir = dnorm(dadd(dir, dscale(wall, 1.5 * (1 - ahead / AP_FEEL))));
		thrust = 0.4;
	}
	// Turn toward it, a little each frame, keeping the ship's up as near as it was
	f = dv(&me->orient.fvec);
	if (ddot(f, dir) < -0.9)
		dir = dnorm(dadd(dir, dscale(dv(&me->orient.rvec), 0.5))); // right behind: around one way
	k = f2fl(FrameTime) * 4;
	if (k > 1)
		k = 1;
	nf = dnorm(dadd(f, dscale(dsub(dir, f), k)));
	v = vv(nf);
	up = me->orient.uvec;
	vm_vector_2_matrix(&me->orient, &v, &up, NULL);
	me->mtype.phys_info.rotvel = vmd_zero_vector;
	z = ddot(dir, nf);

	if (foe)
	{
		Controls.forward_thrust_time = best > 70 && z > 0.8 ? fl2f(f2fl(FrameTime) * thrust) : best < 30 ? -FrameTime / 2 : 0;
		if (now - Ap.strafe > F1_0 * 2 || now < Ap.strafe)
		{
			Ap.strafe = now;
			Ap.side = (rand() & 1) ? 1 : -1;
		}
		Controls.sideways_thrust_time = Ap.side * FrameTime / 2;
		Controls.fire_primary_state = ddot(dnorm(dsub(aim, pos)), nf) > 0.97;
		// A missile now and then, lined up (a mega not close: its blast), a second or few apart
		if (Controls.fire_primary_state && now >= Ap.missile &&
		    Players[Player_num].secondary_ammo[Players[Player_num].secondary_weapon] > 0 &&
		    (Players[Player_num].secondary_weapon != MEGA_INDEX || best > AP_MEGA_NEAR))
		{
			Controls.fire_secondary_state = 1;
			Ap.missile = now + F1_0 + (fix)(rand() % (F1_0 * 2));
		}
	}
	else
	{
		// Slower into a sharp turn just ahead
		if (Ap.at + 1 < Ap.n && dlen(dsub(aim, pos)) < 30 &&
		    ddot(dnorm(dsub(aim, pos)), dnorm(dsub(ap_point(Ap.at + 1), aim))) < 0.3)
			thrust *= 0.5;
		Controls.forward_thrust_time = fl2f(f2fl(FrameTime) * thrust * (z > 0.85 ? 1 : z > 0.5 ? 0.35 : 0));
	}
}

// Steady view: following a pilot (first or third person) without their ship's idle bob. Their game wiggles their ship up and
// down along its own up, a sine once a second of their game's time (controls.c, PF_WIGGLE), and sends us where it is,
// bob and all. Knowing how often it goes, the bob can be measured from the ship's motion along its up over the last
// second (its once-a-second part, taken from the speed so that steady climbing doesn't count) and taken off the view.
#define BOB_N 256
#define BOB_EVERY (F1_0 / 120) // a sample this often, however fast the game draws: a second of them fits
static struct { int on; object *obj; vms_vector last; fix64 sampled; int n, head; fix64 t[BOB_N]; fix d[BOB_N]; } Bob;

static void bob_reset(object *o)
{
	Bob.obj = o;
	Bob.n = Bob.head = 0;
	Bob.sampled = timer_query();
	if (o)
		Bob.last = o->pos;
}

// How far the viewer's ship is off its course by its bob, along its up (0 when off, or not yet known)
static fix bob_now(object *o)
{
	fix64 now = timer_query();
	fix moved, s, c, si = 0, ci = 0;
	int i;

	if (o != Bob.obj)
		bob_reset(o);
	if (!o)
		return 0;
	moved = vm_vec_dist(&o->pos, &Bob.last);
	if (moved > F1_0 * 20)
	{
		bob_reset(o); // respawned, or a jump: start again
		return 0;
	}
	if (now - Bob.sampled >= BOB_EVERY || now < Bob.sampled)
	{
		vms_vector step;

		Bob.sampled = now;
		vm_vec_sub(&step, &o->pos, &Bob.last);
		Bob.last = o->pos;
		i = (Bob.head + Bob.n) % BOB_N;
		if (Bob.n == BOB_N)
			Bob.head = (Bob.head + 1) % BOB_N;
		else
			Bob.n++;
		Bob.t[i] = now;
		Bob.d[i] = vm_vec_dot(&step, &o->orient.uvec);
	}
	// The last second only
	while (Bob.n > 1 && now - Bob.t[Bob.head] > F1_0)
	{
		Bob.head = (Bob.head + 1) % BOB_N;
		Bob.n--;
	}
	if (!Bob.on || Bob.n < 10 || now - Bob.t[Bob.head] < F1_0 * 9 / 10)
		return 0;
	// The speed's once-a-second part: twice its sine and cosine sums over the second
	for (i = 0; i < Bob.n; i++)
	{
		int k = (Bob.head + i) % BOB_N;

		fix_sincos((fix)(Bob.t[k] & 0xffff), &s, &c);
		si += fixmul(Bob.d[k], s);
		ci += fixmul(Bob.d[k], c);
	}
	si *= 2;
	ci *= 2;
	// Its distance now: the speed's integral, over 2 pi
	fix_sincos((fix)(now & 0xffff), &s, &c);
	return fixdiv(fixmul(ci, s) - fixmul(si, c), fl2f(6.2832f));
}

// Moves the view off the bob, following in first person (watch_render_view); off says how far, to put it back
void watch_steady(object *viewer, vms_vector *off)
{
	fix bob = bob_now(viewer);

	*off = vmd_zero_vector;
	if (bob)
	{
		vm_vec_copy_scale(off, &viewer->orient.uvec, bob);
		vm_vec_sub2(&viewer->pos, off);
	}
}

static void ctl_command(char *cmd)
{
	int len = (int)strlen(cmd);

	while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' '))
		cmd[--len] = 0;

	// Joining, the player has the game: the app can only end it. And while the mission downloads, the game is in the
	// middle of joining (watch_progress): only quit, which stops the download
	if ((Play || Watch.busy) && strcmp(cmd, "quit"))
		return;
	if (Replay.on)
	{
		if (!strncmp(cmd, "join ", 5) || !strcmp(cmd, "rescan") || !strncmp(cmd, "say ", 4) || !strncmp(cmd, "name ", 5))
			return; // nobody to join or talk to in a recording
		if (!strcmp(cmd, "quit"))
			Replay.closing = 1;
		replay_command(cmd);
	}

	if (!strncmp(cmd, "follow ", 7))
	{
		int n = atoi(cmd + 7);

		if (Game_wind && is_observer() && n >= 0 && n < N_players && n < MAX_PLAYERS && Players[n].connected == CONNECT_PLAYING)
		{
			set_obs(n);
			Look.p = Look.h = 0;
			Auto.on = 0;
		}
	}
	else if (!strcmp(cmd, "free"))
	{
		if (Game_wind && is_observer())
			reset_obs();
	}
	else if (!strcmp(cmd, "view first") || !strcmp(cmd, "view third"))
	{
		int third = cmd[5] == 't';

		if (Game_wind && is_observer() && is_observing_player() && Obs_at_distance != third)
		{
			Obs_at_distance = third;
			init_cockpit();
		}
	}
	else if (!strncmp(cmd, "size ", 5))
	{
		int w = 0, h = 0;

		if (sscanf(cmd + 5, "%d %d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 7680 && h <= 4320)
		{
			Ctl.want_w = w;
			Ctl.want_h = h;
		}
	}
	else if (!strncmp(cmd, "key ", 4))
	{
		int code = 0, down = 0;

		if (sscanf(cmd + 4, "%d %d", &code, &down) == 2 && flying_key(code))
		{
			if (down)
				Auto.on = 0; // flying takes the camera back
			// Into the game's own input, as if typed in its window (the app's overlay has the keyboard)
			SDL_Event e;

			memset(&e, 0, sizeof(e));
			e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
			e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
			e.key.keysym.sym = key_properties[code].sym;
			SDL_PushEvent(&e);
		}
	}
	else if (!strncmp(cmd, "pan ", 4) || !strncmp(cmd, "orbit ", 6))
	{
		int dx = 0, dy = 0, orbit = cmd[0] == 'o';

		if (sscanf(cmd + (orbit ? 6 : 4), "%d %d", &dx, &dy) == 2 && free_camera())
		{
			dx = dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx;
			dy = dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy;
			if (Auto.on)
			{
				if (orbit)
					auto_turn(dx, dy);
				else
					auto_pan(dx, dy);
			}
			else if (orbit)
				cam_orbit(dx, dy);
			else
				cam_pan(dx, dy);
		}
	}
	else if (!strncmp(cmd, "zoom ", 5))
	{
		// zoom <notches> [<x> <y>]: toward that point of the picture (thousandths), or the middle
		int steps = 0, px = -1, py = -1;

		if (sscanf(cmd + 5, "%d %d %d", &steps, &px, &py) < 3 || px < 0 || px > 1000 || py < 0 || py > 1000)
			px = py = -1;
		if (steps && free_camera())
		{
			steps = steps < -10 ? -10 : steps > 10 ? 10 : steps;
			if (Auto.on)
				auto_zoom(steps);
			else
				cam_zoom(steps, px, py);
		}
	}
	else if (!strncmp(cmd, "pick ", 5))
	{
		// A press in orbit mode: the next drag works around what's at that point of the picture (thousandths)
		int px, py;

		if (sscanf(cmd + 5, "%d %d", &px, &py) == 2 && px >= 0 && px <= 1000 && py >= 0 && py <= 1000)
		{
			Drag.pick = 1;
			Drag.px = px;
			Drag.py = py;
			Drag.last = 0;
		}
	}
	else if (!strncmp(cmd, "mouse ", 6))
	{
		int dx = 0, dy = 0;

		// Looking around with the free camera: the app has the mouse, so the viewer's own mouse settings apply here
		if (sscanf(cmd + 6, "%d %d", &dx, &dy) == 2 && Game_wind && window_get_front() == Game_wind && is_observer() && is_observing_player())
		{
			// Up and down as the viewer's own mouse flies (kconfig.c: not inverted, the mouse forward tips the nose
			// down, like a stick; inverted with kc_mouse[14])
			int invert = PlayerCfg.KeySettings[2][14];

			Look.p = look_clamp(Look.p + (invert ? dy : -dy) * LOOK_PER_DOT, LOOK_MAX_P);
			Look.h = look_clamp(Look.h + dx * LOOK_PER_DOT, LOOK_MAX_H);
			Look.moved = timer_query();
		}
		else if (sscanf(cmd + 6, "%d %d", &dx, &dy) == 2 && Game_wind && window_get_front() == Game_wind && is_observer() && Auto.on)
			auto_turn(dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx, dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy);
		else if (sscanf(cmd + 6, "%d %d", &dx, &dy) == 2 && Game_wind && window_get_front() == Game_wind && is_observer())
		{
			PlayerCfg.ControlType |= CONTROL_USING_MOUSE; // a keyboard or joystick pilot still gets mouse look
			mouse_inject_motion(dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx, dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy);
		}
	}
	else if (!strcmp(cmd, "cam drop"))
		cam_drop();
	else if (!strncmp(cmd, "cam go ", 7))
	{
		Auto.on = 0;
		cam_go(atoi(cmd + 7));
	}
	else if (!strncmp(cmd, "auto ", 5))
		auto_set(atoi(cmd + 5) == 1);
	else if (!strncmp(cmd, "cam forget ", 11))
	{
		int n = atoi(cmd + 11);

		cams_check();
		if (n >= 0 && n < MAX_CAMS)
			Cams.used[n] = 0;
	}
	else if (!strncmp(cmd, "join ", 5))
		ctl_join(cmd + 5);
	else if (!strncmp(cmd, "say ", 4))
		chat_say(cmd + 4);
	else if (!strncmp(cmd, "name ", 5))
		chat_name(cmd + 5);
	else if (!strncmp(cmd, "volume ", 7))
	{
		// The app's volume, 0-100 (0 is muted): sounds and music, scaled from the player's own settings
		int v = atoi(cmd + 7);

		if (v < 0) v = 0;
		if (v > 100) v = 100;
		Watch_volume = v;
		digi_set_digi_volume(GameCfg.DigiVolume * 32768 / 8);
		songs_set_volume(GameCfg.MusicVolume);
	}
	else if (!strncmp(cmd, "steady ", 7))
		Bob.on = atoi(cmd + 7) == 1;
	else if (!strncmp(cmd, "heat ", 5))
		Heat.on = atoi(cmd + 5) == 1;
	else if (!strncmp(cmd, "inset ", 6))
	{
		double in[4];
		int k;

		if (sscanf(cmd + 6, "%lf %lf %lf %lf", &in[0], &in[1], &in[2], &in[3]) == 4)
			for (k = 0; k < 4; k++)
				Inset.want[k] = !(in[k] > 0) ? 0 : in[k] > AUTO_INSET_MAX ? AUTO_INSET_MAX : in[k];
	}
	else if (!strcmp(cmd, "rescan"))
	{
		GameArg.MplWatchHost = NULL;
		Watch.have_direct = 0;
		Watch.have_next = 0;
		if (Game_wind)
			Ctl.close_game = 1;
		else
			scan();
	}
	else if (!strcmp(cmd, "quit"))
	{
		Watch.quit = 1;
		if (Game_wind)
			Ctl.close_game = 1;
	}
}

// Where each pilot's ship is in the picture, for the app's markers over them (which show through walls): a "marks"
// message once a frame, up to 240 a second (the app draws them over the picture a moment later, so the fresher the
// better), right after the frame is drawn (gamerend.c), while the view is still set up. Each mark is
// [player, x, y, distance, radius, sphere], x and y in thousandths of the picture across and down. Not the camera's
// own pilot, nor one being followed (inside their ship, or in plain sight just ahead), nor a dead one. The sphere is
// the ship's hit sphere (fvi.c, check_vector_to_object: a shot hits within its radius, plus the shot's own), in the
// view's own space, for the app to draw it as the game would: its middle, then the ship's right, up and ahead, each
// as long as the radius, in hundredths of the game's units. On the screen, a point there is at x/z and y/z across
// and up from the picture's middle, in halves of its width and height (3d/points.c, g3_project_point).
static int mark_sphere(char *s, int room, const g3s_point *mid, const object *o)
{
	vms_vector a[3], v;
	const vms_vector *axis[3] = {&o->orient.rvec, &o->orient.uvec, &o->orient.fvec};
	int i;

	for (i = 0; i < 3; i++)
	{
		vm_vec_copy_scale(&v, axis[i], o->size);
		g3_rotate_delta_vec(&a[i], &v);
	}
#define H(f) ((int)(f2fl(f) * 100))
	return snprintf(s, room, ",[%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d]", H(mid->p3_x), H(mid->p3_y), H(mid->p3_z),
		H(a[0].x), H(a[0].y), H(a[0].z), H(a[1].x), H(a[1].y), H(a[1].z), H(a[2].x), H(a[2].y), H(a[2].z));
#undef H
}

// The deaths heatmap (Heat), for the app to draw over the game's view (watch_marks): each place a pilot died that's in
// the picture, as [x, y, radius, seen]: where and how big in thousandths of the picture, and 1 if nothing's between it
// and the camera (the app draws the others fainter). From outside the mine (the auto camera's cutaway) all are seen.
#define HEAT_RADIUS (F1_0 * 12)
#define HEAT_NEAR (F1_0 * 3)
#define HEAT_SENT_MAX 160
static int heat_marks(char *s, int room)
{
	int i, n = 0, sent = 0, w = grd_curcanv->cv_bitmap.bm_w, h = grd_curcanv->cv_bitmap.bm_h, seg;

	if (!Heat.on || Play || !Viewer || w <= 0 || h <= 0)
		return 0;
	heat_level();
	seg = find_point_seg(&Viewer->pos, Viewer->segnum); // where the camera really is: -1 outside the mine
	for (i = 0; i < Heat.n && sent < HEAT_SENT_MAX && n < room - 40; i++)
	{
		g3s_point p, top;
		vms_vector up;
		fvi_query fq;
		fvi_info hit;
		int x, y, r, seen = 1, k;

		g3_rotate_point(&p, &Heat.pos[i]);
		if (p.p3_z < HEAT_NEAR)
			continue; // behind the camera, or in it
		g3_project_point(&p);
		if (p.p3_flags & PF_OVERFLOW)
			continue;
		x = (int)(f2fl(p.p3_sx) * 1000 / w);
		y = (int)(f2fl(p.p3_sy) * 1000 / h);
		if (x < -300 || x > 1300 || y < -300 || y > 1300)
			continue;
		vm_vec_scale_add(&up, &Heat.pos[i], &Viewer->orient.uvec, HEAT_RADIUS);
		g3_rotate_point(&top, &up);
		g3_project_point(&top);
		r = (top.p3_flags & PF_OVERFLOW) ? 0 : abs((int)(f2fl(p.p3_sy - top.p3_sy) * 1000 / h));
		if (r <= 0)
			continue;
		if (r > 500)
			r = 500;
		// A wall between it and the camera
		if (seg >= 0)
		{
			fq.p0 = &Viewer->pos;
			fq.p1 = &Heat.pos[i];
			fq.startseg = seg;
			fq.rad = 0;
			fq.thisobjnum = Viewer - Objects;
			fq.ignore_obj_list = NULL;
			fq.flags = FQ_TRANSWALL; // through grates and glass
			k = find_vector_intersection(&fq, &hit);
			if (k == HIT_WALL && vm_vec_dist(&hit.hit_pnt, &Heat.pos[i]) > F1_0 * 2)
				seen = 0;
		}
		n += snprintf(s + n, room - n, "%s[%d,%d,%d,%d]", sent ? "," : "", x, y, r, seen);
		sent++;
	}
	return n;
}

void watch_marks(void)
{
	static fix64 last;
	char s[6000];
	int n, i, first = 1, w = grd_curcanv->cv_bitmap.bm_w, h = grd_curcanv->cv_bitmap.bm_h;
	fix64 now = timer_query();

	if (!Ctl.open || GameArg.MplWatchControl <= 0 || w <= 0 || h <= 0)
		return;
	if (now - last < F1_0 / 240 && now >= last)
		return;
	last = now;
	n = snprintf(s, sizeof(s), "{\"t\":\"marks\",\"m\":[");
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		g3s_point p, top;
		vms_vector up;
		object *o;
		int x, y, r;

		if (i == Player_num || Players[i].connected != CONNECT_PLAYING || Players[i].objnum < 0)
			continue;
		if (is_observing_player() && i == Current_obs_player)
			continue;
		o = &Objects[Players[i].objnum];
		if (o->type != OBJ_PLAYER)
			continue;
		g3_rotate_point(&p, &o->pos);
		if (p.p3_z < F1_0)
			continue; // behind the camera
		g3_project_point(&p);
		if (p.p3_flags & PF_OVERFLOW)
			continue;
		x = (int)(f2fl(p.p3_sx) * 1000 / w);
		y = (int)(f2fl(p.p3_sy) * 1000 / h);
		if (x < -50 || x > 1050 || y < -50 || y > 1050)
			continue;
		// How big the ship is in the picture: its radius, straight up the screen from its middle (thousandths of the
		// picture's height)
		vm_vec_scale_add(&up, &o->pos, &Viewer->orient.uvec, o->size);
		g3_rotate_point(&top, &up);
		g3_project_point(&top);
		r = (top.p3_flags & PF_OVERFLOW) ? 0 : abs((int)(f2fl(p.p3_sy - top.p3_sy) * 1000 / h));
		n += snprintf(s + n, sizeof(s) - n, "%s[%d,%d,%d,%d,%d", first ? "" : ",", i, x, y, f2i(p.p3_z), r);
		n += mark_sphere(s + n, sizeof(s) - n, &p, o);
		n += snprintf(s + n, sizeof(s) - n, "]");
		first = 0;
		if (n >= (int)sizeof(s) - 400)
			break;
	}
	// The dropped cameras (cam_drop), the same way: [camera, x, y, distance]. Not one the view is at.
	n += snprintf(s + n, sizeof(s) - n, "],\"c\":[");
	cams_check();
	for (i = 0, first = 1; i < MAX_CAMS; i++)
	{
		g3s_point p;
		int x, y;

		if (!Cams.used[i])
			continue;
		g3_rotate_point(&p, &Cams.pos[i]);
		if (p.p3_z < F1_0 * 2)
			continue;
		g3_project_point(&p);
		if (p.p3_flags & PF_OVERFLOW)
			continue;
		x = (int)(f2fl(p.p3_sx) * 1000 / w);
		y = (int)(f2fl(p.p3_sy) * 1000 / h);
		if (x < 0 || x > 1000 || y < 0 || y > 1000)
			continue;
		n += snprintf(s + n, sizeof(s) - n, "%s[%d,%d,%d,%d]", first ? "" : ",", i, x, y, f2i(p.p3_z));
		first = 0;
	}
	// The deaths heatmap's places in sight, while it's on (heat_marks)
	n += snprintf(s + n, sizeof(s) - n, "],\"h\":[");
	n += heat_marks(s + n, (int)sizeof(s) - n - 8);
	n += snprintf(s + n, sizeof(s) - n, "]}");
	sendto(Ctl.sock, s, n, 0, (struct sockaddr *)&Ctl.app, sizeof(Ctl.app));
}

static int gcd_of(int a, int b)
{
	while (b)
	{
		int t = a % b;
		a = b;
		b = t;
	}
	return a ? a : 1;
}

// Draws at the size the app asked for, as the options menu does when the resolution changes
static void apply_size(void)
{
	u_int32_t mode;
	int w = Ctl.want_w, h = Ctl.want_h, g;

	Ctl.want_w = Ctl.want_h = 0;
	if (!w || !h)
		return;
	mode = SM(w, h);
	if (mode == Game_screen_mode)
		return;
	g = gcd_of(w, h);
	GameCfg.AspectY = w / g;
	GameCfg.AspectX = h / g;
	GameCfg.ResolutionX = w;
	GameCfg.ResolutionY = h;
	// As the options menu does: leave game screen mode, so going back to it rebuilds the HUD at the new size
	set_screen_mode(SCREEN_MENU);
	gr_set_mode(mode);
	Game_screen_mode = mode;
	if (Game_wind)
	{
		d_event event;

		WINDOW_SEND_EVENT(Game_wind, EVENT_WINDOW_ACTIVATED);
		WINDOW_SEND_EVENT(Game_wind, EVENT_WINDOW_DEACTIVATED);
		WINDOW_SEND_EVENT(Game_wind, EVENT_WINDOW_ACTIVATED);
	}
	game_init_render_buffers(w, h);
}

// Sends the state now and then, and runs the app's commands
static void ctl_tick(void)
{
	char buf[256];
	struct sockaddr_in from;
	fix64 now;

	ctl_open();
	if (!Ctl.open)
		return;

	for (;;)
	{
		socklen_t fromlen = sizeof(from);
		int n = recvfrom(Ctl.sock, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&from, &fromlen);

		if (n <= 0)
			break;
		if (from.sin_family != AF_INET || from.sin_addr.s_addr != htonl(INADDR_LOOPBACK) || from.sin_port != Ctl.app.sin_port)
			continue;
		buf[n] = 0;
		ctl_command(buf);
	}

	now = timer_query();
	// The app's volume, again each second: joining a game and starting a level bring the player's own back
	if (Watch_volume != 100 && (now >= Ctl.volume_at + F1_0 || now < Ctl.volume_at))
	{
		digi_set_digi_volume(GameCfg.DigiVolume * 32768 / 8);
		songs_set_volume(GameCfg.MusicVolume);
		Ctl.volume_at = now;
	}
	if (Game_wind && Watch.state == WS_WATCHING && (now >= Stats.sent_at + F1_0 || now < Stats.sent_at))
	{
		stats_send();
		Stats.sent_at = now;
	}
	if (now >= Ctl.last_sent + CTL_INTERVAL || now < Ctl.last_sent)
	{
		ctl_send_state();
		Ctl.last_sent = now;
	}
}

// What getting the mission from DMDB is up to (dmdb.c): the app shows it as the status, phase "downloading". NULL,
// done: the status goes back to what it was. Runs the app's commands meanwhile; returns 1 when it said to quit.
int watch_progress(const char *a, const char *b)
{
	if (!(GameArg.MplWatch || Play) || GameArg.MplWatchControl <= 0)
		return 0;
	if (!a)
	{
		if (Watch.busy)
		{
			Watch.busy = 0;
			memcpy(Watch.line, Watch.saved, sizeof(Watch.line));
			Ctl.last_sent = 0;
			ctl_tick();
		}
		return Watch.quit;
	}
	if (!Watch.busy)
	{
		memcpy(Watch.saved, Watch.line, sizeof(Watch.saved));
		Watch.busy = 1;
		Ctl.last_sent = 0; // say it now
	}
	set_status(a, b, Play ? "Esc: cancel" : "Esc: quit");
	ctl_tick();
	return Watch.quit;
}

// A message box the game was about to show (newmenu.c, nm_messagebox): with the app in charge (-watch_control)
// nobody is there to press OK on it, and it would sit over the picture, so the app says it instead, a while. Returns
// 1 when the box is taken care of (the caller skips it).
int watch_notice(const char *title, const char *text, int nchoices)
{
	char *c;

	if (!(GameArg.MplWatch || Play) || GameArg.MplWatchControl <= 0)
		return 0;
	// Joining, only on the way in (the app says why it couldn't join), and only a notice: in the game, or given a
	// choice, it's the player's to answer
	if (Play && (Game_wind || nchoices != 1))
		return 0;
	snprintf(Watch.notice, sizeof(Watch.notice), "%s%s%s", title && *title ? title : "", title && *title ? ": " : "",
	         text ? text : "");
	for (c = Watch.notice; *c; c++)
		if (*c == '\n' || *c == '\r' || *c == '\t')
			*c = ' ';
	Watch.notice_at = timer_query();
	Ctl.last_sent = 0; // say it now
	ctl_tick();
	return 1;
}

// Each frame of the scores screen (kmatrix.c): the game's own loop doesn't run there, so the app hears from here
// that the match is between levels or over, and its commands still come in. on 0 when the screen closes.
// Chat, to the app: {"t":"chat","from":n,"name":...,"text":...}, a pilot's message to everyone (n, their number) or an
// observer's (-1, and "self":1 for the viewer's own). The game's colour codes come out.
static struct
{
	char name[CALLSIGN_LEN + 1]; // the viewer's name in chat ("name"), the pilot's callsign when none
	char last[MAX_MESSAGE_LEN];  // what they said last, and when: the host sends it back to every observer
	fix64 last_at;
} Chat;

static void chat_send(int from, const char *name, const char *text, int self)
{
	ctl_buf b;
	char clean[MAX_MESSAGE_LEN + 64];
	int i, n = 0;

	if (!GameArg.MplWatch || !Ctl.open)
		return;
	for (i = 0; text[i] && n < (int)sizeof(clean) - 1; i++)
	{
		if (text[i] == CC_COLOR || text[i] == CC_LSPACING)
		{
			if (text[i + 1])
				i++;
			continue;
		}
		if (text[i] == CC_UNDERLINE)
			continue;
		clean[n++] = text[i];
	}
	clean[n] = 0;
	b.n = 0;
	b.s[0] = 0;
	put(&b, "{\"t\":\"chat\"");
	putf(&b, ",\"from\":%d", from);
	put(&b, ",\"name\":");
	put_str(&b, name, CALLSIGN_LEN);
	put(&b, ",\"text\":");
	put_str(&b, clean, sizeof(clean));
	if (self)
		put(&b, ",\"self\":1");
	put(&b, "}\n");
	ctl_line(b.s, b.n);
}

// A pilot's message (multi.c, multi_do_message): only what they said to everyone, as the game shows observers
void watch_chat(int pnum, const char *text)
{
	const char *colon = strstr(text, ": ");

	if (pnum < 0 || pnum >= MAX_PLAYERS)
		return;
	// "name: ..." or "team: ..." is for that pilot or team only
	if (colon && colon - text >= 1 && colon - text <= CALLSIGN_LEN)
		return;
	chat_send(pnum, Players[pnum].callsign, text, 0);
}

// An observer's message, "name: text" (multi.c, multi_do_obs_message); the viewer's own comes back from the host
void watch_obs_chat(const char *text)
{
	const char *colon = strstr(text, ": ");
	char name[CALLSIGN_LEN + 1];
	int n;

	if (!colon)
		return;
	n = colon - text;
	if (n > CALLSIGN_LEN)
		n = CALLSIGN_LEN;
	memcpy(name, text, n);
	name[n] = 0;
	if (Chat.last[0] && !strcmp(colon + 2, Chat.last) && timer_query() - Chat.last_at < F1_0 * 30 &&
		!strcmp(name, Chat.name[0] ? Chat.name : watch_observer_name() ? watch_observer_name() : Players[Player_num].callsign))
	{
		Chat.last[0] = 0;
		return;
	}
	chat_send(-1, name, colon + 2, 0);
}

// "say <text>": to the host and the other observers, as the game's own observer chat (pilots other than the host
// don't see observers' messages)
static void chat_say(const char *text)
{
	char callsign[CALLSIGN_LEN + 1];
	int n;

	if (!Game_wind || !is_observer() || !(Game_mode & GM_NETWORK))
		return;
	while (*text == ' ')
		text++;
	n = strcspn(text, "\r\n");
	if (n <= 0)
		return;
	if (n > MAX_MESSAGE_LEN - 1)
		n = MAX_MESSAGE_LEN - 1;
	memcpy(Network_message, text, n);
	Network_message[n] = 0;
	// Under the viewer's chat name: the packet carries the observer's name (watch_observer_name)
	memcpy(callsign, Observer_name, sizeof(callsign));
	if (Chat.name[0])
		snprintf(Observer_name, sizeof(Observer_name), "%s", Chat.name);
	multi_send_obs_message();
	memcpy(Observer_name, callsign, sizeof(callsign));
	snprintf(Chat.last, sizeof(Chat.last), "%s", Network_message);
	Chat.last_at = timer_query();
	chat_send(-1, Chat.name[0] ? Chat.name : callsign, Network_message, 1);
	Network_message[0] = 0;
}

// "name <name>": what the viewer is called in chat, letters, digits and - _ only, up to a callsign's length
static void chat_name(const char *text)
{
	int i, n = 0;

	for (i = 0; text[i] && n < CALLSIGN_LEN; i++)
		if ((text[i] >= 'a' && text[i] <= 'z') || (text[i] >= 'A' && text[i] <= 'Z') || (text[i] >= '0' && text[i] <= '9') ||
			text[i] == '-' || text[i] == '_')
			Chat.name[n++] = text[i] >= 'A' && text[i] <= 'Z' ? text[i] - 'A' + 'a' : text[i];
	Chat.name[n] = 0;
}

void watch_scores(int on)
{
	Scores_up = on;
	if (!on)
		return;
	if (Current_mission && Current_level_num == Last_level)
		Watch.over_at = timer_query();
	ctl_tick();
	apply_size();
}

// Join mode, each frame of the lobby screen while waiting for the host to start the game (net_udp_sync_poll): the
// game's own loop doesn't run there. Returns 1 when the app said to quit (leave the lobby).
int watch_lobby(void)
{
	if (!Play)
		return 0;
	Watch.lobby = 1;
	ctl_tick();
	return Watch.quit;
}

// The game being watched is over, so leave it (the watch screen comes back, or with -watch_once the engine quits):
// - its host quit, or every pilot has: their quit messages reach observers too, and mark them disconnected (a pilot
//   leaving the level by the exit isn't: that's another state). A host that only watches never plays, so its own
//   doesn't count.
// - its host has gone quiet mid-level: it crashed or was killed, which nobody tells an observer, and observers never
//   time the host out (net_udp_timeout_check). Its ship data comes several times a second while a level's on;
//   between levels (the scores screen) it can be quiet a while, so only during one. Long enough not to take a
//   stall (lag, lost packets) for its end.
static void host_gone_frame(void)
{
	fix64 now = timer_query();
	int i, anyone = 0;

	if (!Game_wind || Replay.on || Watch.state != WS_WATCHING || !(Game_mode & GM_MULTI) || !is_observer() ||
	    multi_i_am_master() || Scores_up || Ctl.close_game)
		return;
	if (now - Watch.since >= WATCH_SETTLE && N_players > 0)
	{
		for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
			if (Players[i].connected != CONNECT_DISCONNECTED && !(i == 0 && Netgame.host_is_obs))
				anyone = 1;
		if (!Netgame.host_is_obs && Players[0].connected == CONNECT_DISCONNECTED)
		{
			con_printf(CON_URGENT, "Watch: the host left: its game is over\n");
			Ctl.close_game = 1;
			return;
		}
		if (!anyone)
		{
			con_printf(CON_URGENT, "Watch: every pilot has left: the game is over\n");
			Ctl.close_game = 1;
			return;
		}
	}
	if (host_silence() < WATCH_HOST_SILENT)
		return;
	con_printf(CON_URGENT, "Watch: nothing from the host in %d seconds: its game has gone\n", (int)(WATCH_HOST_SILENT / F1_0));
	Ctl.close_game = 1;
}

// Watching, each pilot's name as the host lists them (its game info). The observer's own name sat in the host's slot
// before it joined (-pilot, or "watcher"), and joining a game still in its lobby left it there: the host showed, and
// was recorded, under the observer's name.
static void names_frame(void)
{
	int i;

	if (!Game_wind || Replay.on || Watch.state != WS_WATCHING || !(Game_mode & GM_NETWORK) || !is_observer() ||
	    multi_i_am_master())
		return;
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		if (Netgame.players[i].callsign[0] && strncmp(Players[i].callsign, Netgame.players[i].callsign, CALLSIGN_LEN))
			memcpy(Players[i].callsign, Netgame.players[i].callsign, CALLSIGN_LEN + 1);
}

void watch_frame(void)
{
	ctl_tick();
	if (Play)
	{
		// The player's own game: only the app's quit
		if (Ctl.close_game && Game_wind)
		{
			Ctl.close_game = 0;
			window_close(Game_wind);
		}
		return;
	}
	look_frame();
	auto_frame();
	apply_size();
	names_frame();
	host_gone_frame();
	if (Ctl.close_game && Game_wind)
	{
		Ctl.close_game = 0;
		window_close(Game_wind); // the watch screen comes back and does the rest
	}
}

static int watch_handler(newmenu *menu, d_event *event, void *userdata)
{
	(void)menu; (void)userdata;

	switch (event->type)
	{
		case EVENT_WINDOW_ACTIVATED:
			if (Watch.quit)
				return -2; // close the watch screen, which ends the game
			break;
		case EVENT_IDLE:
			if (Watch.quit)
				return -2;
			watch_poll();
			ctl_tick();
			apply_size();
			Ctl.close_game = 0;
			break;
		case EVENT_WINDOW_DRAW:
			// Joining, the player sees how it's going here too
			if (GameArg.MplWatchControl > 0 && !Play)
			{
				// The app covers this screen with its own: draw nothing that could show through
				gr_set_current_canvas(NULL);
				gr_clear_canvas(BM_XRGB(0, 0, 0));
				return 1;
			}
			break;
		case EVENT_WINDOW_CLOSE:
			net_udp_close();
			Network_status = NETSTAT_MENU;
			break;
		default:
			break;
	}
	return 0;
}

void watch_start(void)
{
	int i;

	watch_pilot();

	memset(&Watch, 0, sizeof(Watch));

	for (i = 0; i < 3; i++)
	{
		Watch.items[i].type = NM_TYPE_TEXT;
		Watch.items[i].text = Watch.line[i];
	}
	// The menu takes its width from its first text, so start with a wide line
	set_status(Play ? "Joining..." : "Looking for games to watch...", "                                ", "Esc: quit");
	Watch.state = WS_IDLE;
	Game_mode = GM_GAME_OVER;
	// A recording (-watch_demo): into it, or say it couldn't, and quit
	if (GameArg.MplWatchDemo)
	{
		if (replay_start())
			return;
		Game_mode = GM_GAME_OVER;
		set_status("Couldn't play that recording.", GameArg.MplWatchDemo, "");
		Watch.state = WS_FAILED;
		Watch.since = timer_query();
	}
	newmenu_do3(GameArg.MplWatchDemo ? "REPLAY" : Play ? "JOIN" : "WATCH", NULL, 3, Watch.items, watch_handler, NULL, 0, NULL);
}

void watch_turned_away(int reason)
{
	Watch.turned_away = 1;
	Watch.refused = reason + 1;
}

// Why the host turned us away, as it said (net_udp_process_dump)
static const char *refused_why(void)
{
	switch (Watch.refused - 1)
	{
		case DUMP_CLOSED:   return "It's closed: its host lets nobody join.";
		case DUMP_FULL:     return "It has no room for another observer.";
		case DUMP_ENDLEVEL: return "It's between levels: trying again.";
		default:            return "Hosts must allow observers.";
	}
}

void watch_game_menu(void)
{
	newmenu_item m[WATCH_MAX_GAMES + 4];
	char labels[WATCH_MAX_GAMES][80];
	int map[WATCH_MAX_GAMES];
	int i, n = 0, others = 0, choice, look_again, quit, options;

	for (i = 0; i < Watch.num_games; i++)
	{
		UDP_netgame_info_lite *g = &Watch.games[i];

		if (same_addr(&g->game_addr, &Watch.host))
			continue;
		snprintf(labels[others], sizeof(labels[others]), "%s: %s, level %d", g->game_name, g->mission_title, (int)g->levelnum);
		memset(&m[n], 0, sizeof(m[n]));
		m[n].type = NM_TYPE_MENU;
		m[n].text = labels[others];
		map[n] = i;
		n++;
		others++;
	}
	memset(&m[n], 0, sizeof(m[0]) * 3);
	look_again = n;  m[n].type = NM_TYPE_MENU; m[n].text = "Look for other games"; n++;
	options = n;     m[n].type = NM_TYPE_MENU; m[n].text = TXT_OPTIONS_; n++;
	quit = n;        m[n].type = NM_TYPE_MENU; m[n].text = TXT_QUIT; n++;

	choice = newmenu_do("WATCH", others ? "Switch to another game" : "No other games seen yet", n, m, NULL, NULL);
	if (choice < 0)
		return;
	if (choice == options)
	{
		do_options_menu();
		return;
	}
	if (choice == quit)
		Watch.quit = 1;
	else if (choice != look_again)
	{
		Watch.have_next = 1;
		Watch.next = Watch.games[map[choice]].game_addr;
	}
	// Leaving the game brings the watch screen back, which does the rest
	window_close(Game_wind);
}

/* ---------- Recording what's watched (-watch_record), and replaying it (-watch_demo) ----------
 *
 * Watching with -watch_record, each game is recorded as a demo (newdemo.c) that has every object in every frame, not
 * just what the watcher's camera drew, and nothing of the watcher's own view: no camera, no HUD, no flashes, and no
 * sounds as they sounded where the camera was, only where in the mine they were made. Its own events (ND_EVENT_WATCH)
 * add what the app shows: each pilot's state, the game's details, the lines the app was sent (kills, stats, chat),
 * and the sounds. When it ends, a .json next to it says what it was, for the app's list of replays.
 *
 * -watch_demo <file> plays one back as if it were being watched: the camera is the app's (follow a pilot, first or
 * third person, fly free, orbit, the auto camera, dropped cameras), the overlay gets its lines again, and the state
 * says where the replay is ("replay"). Commands: pause, play, seek <ms>, speed <percent>.
 */

#define NDW_SOUND 4                // a sound, where it was made (or on what), for the camera to hear it from wherever
#define REC_GAME_EVERY 20          // recorded frames (a second) between the game's details: a replay going anywhere soon has them
#define REPLAY_FLY_SPEED (F1_0*80) // the free camera's speed, flown with the keys (the mine's units a second)
#define REPLAY_CAMERA_SIG (-2)     // the replay camera's signature: no recorded object's (they're shorts from 0)
#define REPLAY_CAMERA_RAD (F1_0*2)    // how near a wall the free camera flies

static struct
{
	int frames;
	time_t started;
	fix64 started_at;
	int level;
	int most; // the most pilots playing in it at once (playing_pilots)
	int humans; // the most of them at once who weren't bots (bot.h)
} Rec;

// The recording's own events, little-endian
typedef struct { ubyte b[ND_WATCH_MAX]; int n; } wbuf;
typedef struct { const ubyte *b; int n, at; } rbuf;

static void w8(wbuf *w, int v)
{
	if (w->n < ND_WATCH_MAX)
		w->b[w->n++] = (ubyte)v;
}
static void w16(wbuf *w, int v) { w8(w, v); w8(w, v >> 8); }
static void w32(wbuf *w, int v) { w16(w, v); w16(w, v >> 16); }
static void wstr(wbuf *w, const char *s, int max)
{
	int n = 0, i;

	while (s && n < max && n < 255 && s[n])
		n++;
	w8(w, n);
	for (i = 0; i < n; i++)
		w8(w, s[i]);
}

static int r8(rbuf *r) { return r->at < r->n ? r->b[r->at++] : 0; }
static int r16(rbuf *r) { int lo = r8(r); return (short)(lo | (r8(r) << 8)); }
static int r32(rbuf *r) { unsigned lo = (unsigned)r16(r) & 0xffff; return (int)(lo | ((unsigned)r16(r) << 16)); }
static void rstr(rbuf *r, char *s, int size)
{
	int n = r8(r), i;

	for (i = 0; i < n; i++)
	{
		int c = r8(r);

		if (i < size - 1)
			s[i] = (char)c;
	}
	s[n < size - 1 ? n : size - 1] = 0;
}

void watch_record_start(void)
{
	memset(&Rec, 0, sizeof(Rec));
	Rec_deaths.n = 0;
	Rec.started = time(NULL);
	Rec.started_at = timer_query();
	Rec.level = Current_level_num;
}

static int bot_mask(void); // below, with the pilots

// The game's details: what the overlay names and colours things by
static void record_game(void)
{
	static wbuf w;
	int i;

	w.n = 0;
	w8(&w, 1); // this layout
	wstr(&w, Netgame.game_name, NETGAME_NAME_LEN);
	wstr(&w, Netgame.mission_title, MISSION_NAME_LEN);
	wstr(&w, Netgame.mission_name, 8);
	w8(&w, Netgame.gamemode);
	w32(&w, Netgame.KillGoal);
	w8(&w, Netgame.host_is_obs);
	w8(&w, Netgame.team_vector);
	wstr(&w, Netgame.team_name[0], CALLSIGN_LEN);
	wstr(&w, Netgame.team_name[1], CALLSIGN_LEN);
	w16(&w, Netgame.PacketsPerSec);
	w8(&w, MAX_PLAYERS);
	for (i = 0; i < MAX_PLAYERS; i++)
		w8(&w, Netgame.players[i].color);
	w8(&w, bot_mask()); // which pilots are bots (added after: older replays read layout 1 without it)
	newdemo_record_watch(NDW_GAME, w.b, w.n);
}

// Each pilot, as the overlay and the cockpit show them
static void record_pilots(void)
{
	static wbuf w;
	int i, k;

	w.n = 0;
	w8(&w, 1); // this layout
	w8(&w, N_players);
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		player *p = &Players[i];

		wstr(&w, p->callsign, CALLSIGN_LEN);
		w8(&w, p->connected);
		w32(&w, p->shields);
		w32(&w, p->energy);
		w32(&w, (int)p->flags);
		w8(&w, p->laser_level);
		w8(&w, p->primary_weapon);
		w8(&w, p->secondary_weapon);
		w8(&w, p->primary_weapon_flags);
		w8(&w, p->secondary_weapon_flags);
		for (k = 0; k < MAX_PRIMARY_WEAPONS; k++)
			w16(&w, p->primary_ammo[k]);
		for (k = 0; k < MAX_SECONDARY_WEAPONS; k++)
			w16(&w, p->secondary_ammo[k]);
		w16(&w, p->net_kills_total);
		w16(&w, p->net_killed_total);
		w16(&w, p->KillGoalCount);
		w32(&w, p->score);
	}
	newdemo_record_watch(NDW_PILOTS, w.b, w.n);
}

// The pilots playing now: not those who've left, nor (watching) those not heard from in 15 seconds, whose game died
// without a word (an observer's never told they've gone: net_udp_timeout_check)
static int playing_pilots(void)
{
	int i, n = 0;

	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		if (Players[i].connected != CONNECT_PLAYING)
			continue;
		if (is_observer() && i != Player_num && Netgame.players[i].LastPacketTime &&
		    timer_query() - Netgame.players[i].LastPacketTime >= F1_0 * 15)
			continue;
		n++;
	}
	return n;
}

// Which pilots are bots, as bits; and how many of those playing aren't
static int bot_mask(void)
{
	int i, m = 0;

	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		if (bot_is_pilot_bot(i))
			m |= 1 << i;
	return m;
}

static int playing_humans(void)
{
	int i, n = playing_pilots();

	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
		if (Players[i].connected == CONNECT_PLAYING && bot_is_pilot_bot(i))
			n--;
	return n;
}

void watch_record_frame(void)
{
	int n;

	if (!Newdemo_record_all)
		return;
	n = playing_pilots();
	if (n > Rec.most)
		Rec.most = n;
	n = playing_humans();
	if (n > Rec.humans)
		Rec.humans = n;
	if (Rec.frames % REC_GAME_EVERY == 0)
		record_game();
	record_pilots();
	Rec.frames++;
}

// A one-off sound (digiobj.c): on an object (its signature) or at a place, as loud and as far as it carries
void watch_record_sound(int soundnum, int signature, int segnum, const vms_vector *pos, fix max_volume, fix max_distance)
{
	wbuf w;

	if (!Newdemo_record_all)
		return;
	w.n = 0;
	w16(&w, soundnum);
	w8(&w, signature >= 0);
	w16(&w, (short)signature); // as the recording keeps objects' signatures (newdemo.c, nd_write_object)
	w16(&w, segnum);
	w32(&w, pos->x);
	w32(&w, pos->y);
	w32(&w, pos->z);
	w32(&w, max_volume);
	w32(&w, max_distance);
	newdemo_record_watch(NDW_SOUND, w.b, w.n);
}

static void clean_name(char *s)
{
	for (; *s; s++)
		if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') || (*s >= '0' && *s <= '9') || *s == '-' || *s == '_'))
			*s = '_';
}

// watch-<date>-<time>-<mission>: by when it was watched, so the app's list sorts by it
void watch_record_name(char *name, int size)
{
	struct tm *t = localtime(&Rec.started);
	char mission[32];

	snprintf(mission, sizeof(mission), "%s", Netgame.mission_name[0] ? Netgame.mission_name : Current_mission_filename);
	clean_name(mission);
	if (t)
		snprintf(name, size, "watch-%04d%02d%02d-%02d%02d%02d-%s", t->tm_year + 1900, t->tm_mon + 1, t->tm_mday,
			t->tm_hour, t->tm_min, t->tm_sec, mission);
	else
		snprintf(name, size, "watch-%s", mission);
}

// What the recording was, next to it (<name>.json): for the app's list of replays, without reading the recording
void watch_record_done(const char *filename)
{
	ctl_buf b;
	char path[PATH_MAX];
	const char *base = strrchr(filename, '/');
	PHYSFS_file *f;
	int i, len;

	base = base ? base + 1 : filename;
	len = (int)strlen(filename);
	if (len < 4 || len >= (int)sizeof(path))
		return;
	snprintf(path, sizeof(path), "%.*s.json", len - 4, filename);
	b.n = 0;
	b.s[0] = 0;
	put(&b, "{\"v\":1,\"file\":");
	put_str(&b, base, 200);
	putf(&b, ",\"started\":%d", (int)Rec.started);
	putf(&b, ",\"seconds\":%d", (int)((timer_query() - Rec.started_at) / F1_0));
	put(&b, ",\"game\":");
	put_str(&b, Netgame.game_name, NETGAME_NAME_LEN);
	put(&b, ",\"mission\":");
	put_str(&b, Netgame.mission_title, MISSION_NAME_LEN);
	put(&b, ",\"mission_file\":");
	put_str(&b, Netgame.mission_name, 8);
	putf(&b, ",\"level\":%d", Rec.level);
	putf(&b, ",\"last_level\":%d", Current_level_num);
	putf(&b, ",\"mode\":%d", Netgame.gamemode);
	putf(&b, ",\"teams\":%d", (Game_mode & GM_TEAM) ? 1 : 0);
	// Who's in players may have left before it began: this many played together in it
	putf(&b, ",\"pilots\":%d", Rec.most);
	// Of them, the most at once who weren't bots (bot.h): 0 for a game only bots played
	putf(&b, ",\"humans\":%d", Rec.humans);
	put(&b, ",\"players\":[");
	for (i = 0; i < N_players && i < MAX_PLAYERS; i++)
	{
		if (i)
			put(&b, ",");
		putf(&b, "{\"id\":%d,\"name\":", i);
		put_str(&b, Players[i].callsign, CALLSIGN_LEN);
		putf(&b, ",\"kills\":%d", Players[i].net_kills_total);
		putf(&b, ",\"deaths\":%d", Players[i].net_killed_total);
		putf(&b, ",\"team\":%d", (Game_mode & GM_TEAM) ? get_team(i) : -1);
		putf(&b, ",\"color\":%d", (Game_mode & GM_TEAM) ? get_color_for_team(get_team(i)) : Netgame.players[i].color);
		if (bot_is_pilot_bot(i))
			put(&b, ",\"bot\":1");
		put(&b, "}");
	}
	put(&b, "]");
	f = PHYSFSX_openWriteBuffered(path);
	if (!f)
		return;
	PHYSFS_write(f, b.s, 1, b.n);
	// Each death in it, where it happened (heat_add): [level, x, y, z, segment, killer, killed], for heatmaps of where
	// pilots die across games. Many, so not in the buffer.
	PHYSFSX_printf(f, ",\"deaths\":[");
	for (i = 0; i < Rec_deaths.n; i++)
		PHYSFSX_printf(f, "%s[%d,%d,%d,%d,%d,%d,%d]", i ? "," : "", Rec_deaths.d[i].level, Rec_deaths.d[i].x,
			Rec_deaths.d[i].y, Rec_deaths.d[i].z, Rec_deaths.d[i].seg, Rec_deaths.d[i].killer, Rec_deaths.d[i].killed);
	PHYSFSX_printf(f, "]}\n");
	PHYSFS_close(f);
}

// ----- Replaying -----

int watch_replaying(void)
{
	return Replay.on;
}

int watch_replay_closing(void)
{
	return Replay.closing;
}

fix watch_replay_scale(fix frame_time)
{
	return Replay.on ? (fix)(frame_time * Replay.speed) : frame_time;
}

// The camera, made afresh for a level (loading one fills the object it is): where the pilots are, by the auto camera
// The camera: Objects[0], which reading a frame keeps (newdemo.c, reset_objects(1)), at the start of the mine
static void replay_make_camera(void)
{
	object *cam = &Objects[0];

	cam->type = OBJ_PLAYER;
	cam->id = Player_num;
	cam->signature = REPLAY_CAMERA_SIG;
	cam->render_type = RT_NONE;
	cam->control_type = CT_NONE;
	cam->movement_type = MT_NONE;
	cam->flags = 0;
	cam->size = Polygon_models[Player_ship->model_num].rad;
	cam->segnum = 0;
	compute_segment_center(&cam->pos, &Segments[0]);
	cam->last_pos = cam->pos;
	cam->orient = vmd_identity_matrix;
	cam->mtype.phys_info.velocity = vmd_zero_vector;
	cam->mtype.phys_info.rotvel = vmd_zero_vector;
	Viewer = ConsoleObject = cam;
	Players[Player_num].objnum = 0;
	Last_pos = cam->pos;
	Last_orient = cam->orient;
}

static void replay_place_camera(void)
{
	replay_make_camera();
	Cams.level = -1; // dropped cameras were for the last level
}

// Each frame read: reading took every object out of the mine, the camera too (newdemo.c)
void watch_replay_link_camera(void)
{
	int seg;

	if (!Replay.on)
		return;
	if (Replay.placed_level != Current_level_num)
	{
		Replay.placed_level = Current_level_num;
		replay_place_camera();
	}
	else if (Replay.have_cam && (ConsoleObject != &Objects[0] || Objects[0].signature != REPLAY_CAMERA_SIG))
	{
		// The same level set up again (going back to the recording's start does): the level's own player object took
		// the camera's place, at the start, and with a recorded ship's signature, so playing on pulled the camera to
		// that ship and back each frame (newdemo.c, interpolating). The camera again, where it was.
		// Only a look ahead (paused) leaves the mine's object lists as they were: otherwise this frame emptied them
		if (Newdemo_vcr_state == ND_STATE_PAUSED && Objects[0].segnum >= 0)
			obj_unlink(0);
		replay_make_camera();
		Objects[0].pos = Objects[0].last_pos = Replay.cam.pos;
		Objects[0].orient = Replay.cam.orient;
		Objects[0].next = Objects[0].prev = Objects[0].segnum = -1;
		seg = Replay.cam.segnum;
		obj_link(0, seg < 0 || seg > Highest_segment_index ? 0 : seg);
		Last_pos = Objects[0].pos;
		Last_orient = Objects[0].orient;
		Replay.cam = Objects[0];
		return;
	}
	if (Newdemo_vcr_state == ND_STATE_PAUSED)
		return; // a frame looked at ahead (interpolating) or none: the objects stayed in the mine
	seg = Viewer->segnum;
	if (seg < 0 || seg > Highest_segment_index)
		seg = 0;
	Viewer->next = Viewer->prev = Viewer->segnum = -1;
	obj_link(Viewer - Objects, seg);
	Replay.cam = *Viewer;
	Replay.have_cam = 1;
}

// Which object is each pilot's ship, this frame (a recording has no player numbers, just ships)
static void replay_pilots_ships(void)
{
	int i;

	for (i = 0; i < MAX_PLAYERS; i++)
		Players[i].objnum = -1;
	for (i = 1; i <= Highest_object_index; i++)
		if (Objects[i].type == OBJ_PLAYER && Objects[i].id < MAX_PLAYERS && Objects[i].id != Player_num)
			Players[Objects[i].id].objnum = i;
	Players[Player_num].objnum = ConsoleObject - Objects;
	for (i = 0; i < MAX_PLAYERS; i++)
		if (Players[i].flags & PLAYER_FLAGS_INVULNERABLE)
			Players[i].invulnerable_time = GameTime64;
}

// Following a pilot: from their cockpit, or behind them (as watching does, gamecntl.c)
static void replay_follow(void)
{
	int n = Players[Current_obs_player].objnum;
	vms_vector pos;

	if (n < 0 || n > Highest_object_index)
		return; // between lives: the camera waits where it is
	pos = Objects[n].pos;
	if (Obs_at_distance)
		vm_vec_scale_add2(&pos, &Objects[n].orient.fvec, -F1_0 * (PlayerCfg.ObsIncreaseThirdPersonDist[get_observer_game_mode()] ? 30 : 20));
	ConsoleObject->orient = Objects[n].orient;
	cam_move_to(&pos);
}

// The free camera, flown with the keys and the mouse: straight there, through nothing in the way, nothing to stop it
static void replay_fly(void)
{
	vms_angvec a;
	vms_vector pos = ConsoleObject->pos;

	a.p = Controls.pitch_time / 2;
	a.b = Controls.bank_time / 2;
	a.h = Controls.heading_time / 2;
	if (a.p || a.b || a.h)
	{
		vms_matrix turn, m;

		vm_angles_2_matrix(&turn, &a);
		vm_matrix_x_matrix(&m, &ConsoleObject->orient, &turn);
		ConsoleObject->orient = m;
		check_and_fix_matrix(&ConsoleObject->orient);
	}
	vm_vec_scale_add2(&pos, &ConsoleObject->orient.fvec, fixmul(REPLAY_FLY_SPEED, Controls.forward_thrust_time));
	vm_vec_scale_add2(&pos, &ConsoleObject->orient.rvec, fixmul(REPLAY_FLY_SPEED, Controls.sideways_thrust_time));
	vm_vec_scale_add2(&pos, &ConsoleObject->orient.uvec, fixmul(REPLAY_FLY_SPEED, Controls.vertical_thrust_time));
	// In the mine, walls stop it, as they stop the camera watching (it flies as a ship there); outside it (the auto
	// camera and orbiting can leave), it flies in freely
	if (find_point_seg(&ConsoleObject->pos, ConsoleObject->segnum) >= 0 && !vm_vec_equal(&pos, &ConsoleObject->pos))
	{
		fvi_query fq;
		fvi_info hit;

		fq.p0 = &ConsoleObject->pos;
		fq.p1 = &pos;
		fq.startseg = find_point_seg(&ConsoleObject->pos, ConsoleObject->segnum);
		fq.rad = REPLAY_CAMERA_RAD;
		fq.thisobjnum = ConsoleObject - Objects;
		fq.ignore_obj_list = NULL;
		fq.flags = 0; // walls only
		if (find_vector_intersection(&fq, &hit) == HIT_WALL)
			pos = ConsoleObject->pos; // against a wall: no further that way
	}
	// Moving it also finds its segment again: going free from following puts it back where it was, segment and all
	cam_move_to(&pos);
}

// After each frame played (game.c): the camera, wherever the app has it
void watch_replay_frame(void)
{
	if (!Replay.on || !ConsoleObject)
		return;
	replay_pilots_ships();
	if (is_observing_player())
		replay_follow();
	else if (!Auto.on)
		replay_fly();
}

// The game's own playback keys would move it about behind the app's back: the app has pause, seek and speed
int watch_replay_key(int key)
{
	if (!Replay.on)
		return 0;
	switch (key)
	{
		case KEY_ESC:
		case KEY_PAUSE:
		case KEY_UP:
		case KEY_DOWN:
		case KEY_LEFT:
		case KEY_RIGHT:
		case KEY_CTRLED + KEY_LEFT:
		case KEY_CTRLED + KEY_RIGHT:
		case KEY_SHIFTED + KEY_LEFT:
		case KEY_SHIFTED + KEY_RIGHT:
			return 1;
	}
	return 0;
}

// A line recorded for the app, as it was sent (kills, stats, chat). Its "game" is the replay's: going back, the app's
// charts start over.
static void replay_send_line(const char *s, int n)
{
	static char in[ND_WATCH_MAX + 1], out[ND_WATCH_MAX + 32];
	const char *g;
	int k, at;

	if (!Ctl.open || n <= 0 || n > ND_WATCH_MAX)
		return;
	memcpy(in, s, n);
	in[n] = 0;
	if (in[0] != '{')
		return;
	// When it happened in the recording ("at", ms): lines come in bursts when going somewhere
	at = (int)(((long long)newdemo_replay_time() * 1000) >> 16);
	g = strstr(in, "\"game\":");
	if (!g)
		n = snprintf(out, sizeof(out), "{\"at\":%d,%s", at, in + 1);
	else
	{
		k = (int)(g - in) + 7;
		g = in + k;
		while (*g == '-' || (*g >= '0' && *g <= '9'))
			g++;
		n = snprintf(out, sizeof(out), "{\"at\":%d,%.*s%d%s", at, k - 1, in + 1, Replay.game, g);
	}
	if (n > 0 && n < (int)sizeof(out))
		sendto(Ctl.sock, out, n, 0, (struct sockaddr *)&Ctl.app, sizeof(Ctl.app));
}

static void replay_game(rbuf *r)
{
	int i, n;

	if (r8(r) != 1)
		return;
	rstr(r, Netgame.game_name, sizeof(Netgame.game_name));
	rstr(r, Netgame.mission_title, sizeof(Netgame.mission_title));
	rstr(r, Netgame.mission_name, sizeof(Netgame.mission_name));
	Netgame.gamemode = r8(r);
	Netgame.KillGoal = r32(r);
	Netgame.host_is_obs = r8(r);
	Netgame.team_vector = r8(r);
	rstr(r, Netgame.team_name[0], sizeof(Netgame.team_name[0]));
	rstr(r, Netgame.team_name[1], sizeof(Netgame.team_name[1]));
	Netgame.PacketsPerSec = r16(r);
	n = r8(r);
	for (i = 0; i < n; i++)
	{
		int c = r8(r);

		if (i < MAX_PLAYERS)
			Netgame.players[i].color = c;
	}
	// Which pilots are bots (bot.h: by their rank); a recording from before says nobody
	n = r->at < r->n ? r8(r) : 0;
	for (i = 0; i < MAX_PLAYERS; i++)
		Netgame.players[i].rank = (n >> i) & 1 ? 0 : 1;
}

static void replay_pilots(rbuf *r)
{
	int i, k, n;

	if (r8(r) != 1)
		return;
	n = r8(r);
	if (n > OBSERVER_PLAYER_ID)
		n = OBSERVER_PLAYER_ID; // the replay's own camera is that one
	for (i = 0; i < n; i++)
	{
		player *p = &Players[i];

		rstr(r, p->callsign, sizeof(p->callsign));
		p->connected = r8(r);
		p->shields = r32(r);
		p->energy = r32(r);
		p->flags = (uint)r32(r);
		p->laser_level = r8(r);
		p->primary_weapon = (sbyte)r8(r);
		p->secondary_weapon = (sbyte)r8(r);
		p->primary_weapon_flags = r8(r);
		p->secondary_weapon_flags = r8(r);
		for (k = 0; k < MAX_PRIMARY_WEAPONS; k++)
			p->primary_ammo[k] = (ushort)r16(r);
		for (k = 0; k < MAX_SECONDARY_WEAPONS; k++)
			p->secondary_ammo[k] = (ushort)r16(r);
		p->net_kills_total = r16(r);
		p->net_killed_total = r16(r);
		p->KillGoalCount = r16(r);
		p->score = r32(r);
	}
	N_players = n;
}

// A sound where it was made, heard from wherever the camera is now
static void replay_sound(rbuf *r)
{
	int sound = r16(r), on_object = r8(r), signature = r16(r), seg = r16(r), objnum = -1;
	vms_vector pos;
	fix max_volume, max_distance;

	pos.x = r32(r);
	pos.y = r32(r);
	pos.z = r32(r);
	max_volume = r32(r);
	max_distance = r32(r);
	if (on_object)
		objnum = newdemo_find_object(signature);
	if (objnum > 0)
		digi_link_sound_to_object3(sound, objnum, 0, max_volume, max_distance, -1, -1);
	else if (seg >= 0 && seg <= Highest_segment_index)
		digi_link_sound_to_pos2(sound, seg, 0, &pos, 0, max_volume, max_distance);
}

// A kill read in a replay, for its deaths heatmap: where it was, from the line (recorded since it's had it), or where
// the pilot's ship is as it's read (older recordings)
static void heat_replay_kill(const unsigned char *data, int len)
{
	char line[ND_WATCH_MAX + 1];
	const char *k;
	vms_vector at;
	int x, y, z, killed;

	if (len <= 11 || len > ND_WATCH_MAX || strncmp((const char *)data, "{\"t\":\"kill\"", 11))
		return;
	memcpy(line, data, len);
	line[len] = 0;
	k = strstr(line, "\"pos\":[");
	if (k && sscanf(k + 7, "%d,%d,%d", &x, &y, &z) == 3)
	{
		at.x = i2f(x);
		at.y = i2f(y);
		at.z = i2f(z);
		heat_add_at(&at);
		return;
	}
	k = strstr(line, "\"killed\":");
	if (!k)
		return;
	killed = atoi(k + 9);
	if (killed >= 0 && killed < MAX_PLAYERS && Players[killed].objnum >= 0 && Players[killed].objnum <= Highest_object_index)
		heat_add_at(&Objects[Players[killed].objnum].pos);
}

void watch_replay_event(int what, const unsigned char *data, int len)
{
	rbuf r;

	if (!Replay.on)
		return;
	if (what == NDW_LINE)
		bot_dump_line(data, len);
	r.b = data;
	r.n = len;
	r.at = 0;
	switch (what)
	{
		case NDW_PILOTS:
			replay_pilots(&r);
			break;
		case NDW_GAME:
			replay_game(&r);
			break;
		case NDW_SOUND:
			if (Newdemo_vcr_state == ND_STATE_PLAYBACK && !Replay.scanning)
				replay_sound(&r);
			break;
		case NDW_LINE:
			if (Replay.scanning)
				break;
			// Each kill, there or on the way somewhere
			if (Newdemo_vcr_state == ND_STATE_PLAYBACK || Newdemo_vcr_state == ND_STATE_FASTFORWARD)
				heat_replay_kill(data, len);
			if (Newdemo_vcr_state != ND_STATE_PLAYBACK)
			{
				// Going somewhere (or a frame looked at ahead): the kills on the way, for the app's kill list; of
				// the stats only the last, once there; no chat
				if (len > 12 && len <= ND_WATCH_MAX && !strncmp((const char *)data, "{\"t\":\"stats\"", 12))
				{
					memcpy(Replay.stats, data, len);
					Replay.stats_n = len;
				}
				else if (Newdemo_vcr_state == ND_STATE_FASTFORWARD && len > 11 && !strncmp((const char *)data, "{\"t\":\"kill\"", 11))
					replay_send_line((const char *)data, len);
				break;
			}
			replay_send_line((const char *)data, len);
			break;
	}
}

static void replay_seek(fix to)
{
	// Going back reads the recording from its start, which sets up the game afresh: the camera stays as it was
	int obs = Current_obs_player, third = Obs_at_distance, autocam = Auto.on, level = Current_level_num;
	vms_vector pos = ConsoleObject->pos;
	vms_matrix orient = ConsoleObject->orient;

	if (to < 0)
		to = 0;
	if (to > Replay.length)
		to = Replay.length;
	if (to < newdemo_replay_time() || Replay.peeked)
		Replay.game++; // back (or from scrubbing, which reads from the start): the app's charts and kills start over
	Replay.stats_n = 0;
	newdemo_replay_seek(to, Replay.peeked);
	Replay.peeked = 0;
	if (Current_level_num == level)
	{
		ConsoleObject->orient = orient;
		cam_move_to(&pos);
	}
	Current_obs_player = obs;
	Obs_at_distance = third;
	Auto.on = autocam;
	if (Replay.stats_n)
		replay_send_line(Replay.stats, Replay.stats_n);
	Replay.stats_n = 0;
	HUD_clear_messages();
	ctl_send_state();
}

// Scrubbing (the app's replay bar, being dragged): straight to about there, for the picture (newdemo_replay_peek).
// Letting go seeks, which reads it from the start and puts the rest right: the doors, the kills, the charts.
static void replay_peek(fix to)
{
	int obs = Current_obs_player, third = Obs_at_distance, autocam = Auto.on, ok;

	if (to < 0)
		to = 0;
	if (to > Replay.length)
		to = Replay.length;
	Replay.scanning = 1; // what's read on the way isn't for the app: the seek after sends it
	ok = newdemo_replay_peek(to);
	Replay.scanning = 0;
	if (!ok)
	{
		replay_seek(to);
		return;
	}
	Replay.peeked = 1;
	Current_obs_player = obs;
	Obs_at_distance = third;
	Auto.on = autocam;
	HUD_clear_messages();
}

static void replay_command(const char *cmd)
{
	if (!Game_wind || Newdemo_state != ND_STATE_PLAYBACK)
		return;
	if (!strcmp(cmd, "pause"))
		Newdemo_vcr_state = ND_STATE_PAUSED;
	else if (!strcmp(cmd, "play"))
	{
		if (newdemo_replay_at_end())
			replay_seek(0); // from the start again
		Newdemo_vcr_state = ND_STATE_PLAYBACK;
	}
	else if (!strncmp(cmd, "seek ", 5))
		replay_seek((fix)(((long long)atoi(cmd + 5) << 16) / 1000));
	else if (!strncmp(cmd, "peek ", 5))
		replay_peek((fix)(((long long)atoi(cmd + 5) << 16) / 1000));
	else if (!strncmp(cmd, "speed ", 6))
	{
		int pc = atoi(cmd + 6);

		pc = pc < 10 ? 10 : pc > 800 ? 800 : pc;
		Replay.speed = pc / 100.0;
	}
	else
		return;
	ctl_send_state();
}

// Opens the recording (-watch_demo) straight into the game, paused at nothing: returns 0 if it couldn't
static int replay_start(void)
{
	memset(&Replay, 0, sizeof(Replay));
	set_status("", "", "");
	Replay.on = 1;
	Replay.speed = 1;
	Replay.placed_level = -1;
	Replay.have_cam = 0;
	Replay.game = 1;
	Game_mode = GM_OBSERVER;
	Viewer = ConsoleObject = &Objects[0];
	newdemo_start_playback((char *)GameArg.MplWatchDemo);
	if (Newdemo_state != ND_STATE_PLAYBACK || !Game_wind)
	{
		Replay.on = 0;
		return 0;
	}
	if (bot_dumping())
		bot_dump_replay(); // every frame to a file, for tool/botstats.py: quits when done
	// How long it is: read it all once
	Replay.scanning = 1;
	newdemo_replay_seek(0x7fff0000, 0);
	Replay.length = newdemo_replay_time();
	newdemo_replay_seek(0, 0);
	Replay.scanning = 0;
	Newdemo_vcr_state = ND_STATE_PLAYBACK;
	select_cockpit(CM_FULL_SCREEN);
	auto_set(1); // every pilot in view, to start with
	return 1;
}

#endif
