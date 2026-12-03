/*
 * Watch mode (-watch): open straight into a netgame as an observer.
 *
 * The watch screen takes the main menu's place. It asks the tracker (and the LAN, and -watch_host)
 * for games, keeps those running this version, and asks to join each one as an observer until a
 * host lets it in. Hosts don't say whether they take observers, so asking is the only way to know;
 * a host that turns us away is skipped for a while. When the game closes (it ended, or the viewer
 * picked another game from the Esc menu), the watch screen comes back and carries on.
 */

#ifdef USE_UDP

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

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
#include "weapon.h"
#include "screens.h"
#include "config.h"
#include "kconfig.h"
#include "mouse.h"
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
#define WATCH_FORMING_TIME (F1_0*3)   // how often to look again while a game is still in its lobby
#define WATCH_SKIP_TIME    (F1_0*120) // how long a game that turned us away is skipped
#define WATCH_MAX_GAMES    20         // games kept for the in-game menu
#define WATCH_MAX_SKIP     32
#define WATCH_PILOT        "watcher"

enum { WS_IDLE, WS_SCANNING, WS_CONNECTING, WS_JOINING, WS_WATCHING, WS_WAITING };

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
	int quit, turned_away;
	UDP_netgame_info_lite games[WATCH_MAX_GAMES];
	int num_games, candidate;
	int num_forming;             // games still in their lobby (or between levels)
	char forming[NETGAME_NAME_LEN+1];
	fix64 retry;
	watch_skip skip[WATCH_MAX_SKIP];
	int num_skip;
	char line[3][100];
	newmenu_item items[4];
} Watch;

static int same_addr(struct _sockaddr *a, struct _sockaddr *b)
{
	return !memcmp(&a->sin_addr, &b->sin_addr, sizeof(a->sin_addr)) && a->sin_port == b->sin_port;
}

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

// The viewer's pilot: -pilot if given, otherwise a "watcher" pilot made on first use
static void watch_pilot(void)
{
	char filename[PATH_MAX];

	if (Players[Player_num].callsign[0])
		return;
	strncpy(Players[Player_num].callsign, WATCH_PILOT, CALLSIGN_LEN);
	Players[Player_num].callsign[CALLSIGN_LEN] = 0;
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

	// -watch_host, looked up once the network is up (Windows can't before)
	if (GameArg.MplWatchHost && !Watch.have_direct)
	{
		char host[128];
		char *colon;
		int port = UDP_PORT_DEFAULT;

		snprintf(host, sizeof(host), "%s", GameArg.MplWatchHost);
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

static void scan(void)
{
	if (!open_network())
	{
		set_status("Can't open the network port.", "Is the game already running?", "Esc: quit");
		Watch.retry = WATCH_RETRY_TIME;
		Watch.state = WS_WAITING;
		Watch.since = timer_query();
		return;
	}
	num_active_udp_games = 0;
	memset(Active_udp_games, 0, sizeof(Active_udp_games));
	ask_for_games();
	Watch.state = WS_SCANNING;
	Watch.since = Watch.last_request = timer_query();
	if (Watch.have_direct)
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
	set_status("Asking to watch:", name, "Esc: quit");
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

	Watch.retry = WATCH_RETRY_TIME;
	if (Watch.num_forming)
	{
		// Observers can only join once a game has started, so look again soon
		set_status("Waiting for a game to start:", Watch.forming, "Esc: quit");
		Watch.retry = WATCH_FORMING_TIME;
	}
	else
	{
		if (Watch.have_direct && !Watch.num_games)
			set_status("The game didn't answer.", "It may have ended.", "Esc: quit");
		else if (Watch.have_direct)
			set_status("The game didn't let us in.", "Hosts must allow observers.", "Esc: quit");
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
				join_failed();
				break;
			}
			if (Netgame.protocol.udp.valid != 1)
				break;
			if (Netgame.game_status != NETSTAT_PLAYING)
			{
				join_failed();
				break;
			}
			{
				char text[100];

				snprintf(text, sizeof(text), "%.30s", Netgame.mission_title);
				set_status("Joining as an observer:", Netgame.game_name, text);
			}
			Watch.state = WS_JOINING;
			// If joining fails once the level has loaded, closing the game window comes back to the main
			// loop without returning here; the next poll finds WS_JOINING and moves on.
			net_udp_do_join_game(1);
			if (Game_wind)
			{
				// In the game; when its window closes, the next poll finds WS_WATCHING
				Watch.state = WS_WATCHING;
				set_status("", "", "");
			}
			else
				join_failed();
			break;

		case WS_JOINING:
			join_failed();
			break;

		case WS_WATCHING:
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

// What a pilot is carrying, as the game's own HUD shows it (gauges.c): observers get it from the pilots' ship
// status packets (multi_do_ship_status) and their shields from the observer data
static void put_loadout(ctl_buf *b, const player *p)
{
	int i;

	putf(b, ",\"shields\":%d", f2ir(p->shields));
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
	putf(b, ",\"cloaked\":%d", (p->flags & PLAYER_FLAGS_CLOAKED) ? 1 : 0);
	putf(b, ",\"invulnerable\":%d", (p->flags & PLAYER_FLAGS_INVULNERABLE) ? 1 : 0);
}

static const char *phase_name(void)
{
	if (Game_wind && Watch.state == WS_WATCHING)
		return "watching";
	switch (Watch.state)
	{
		case WS_SCANNING:   return "scanning";
		case WS_CONNECTING: return "connecting";
		case WS_JOINING:    return "joining";
		case WS_WAITING:    return Watch.num_forming ? "lobby" : "waiting";
		default:            return "starting";
	}
}

static void ctl_send_state(void)
{
	ctl_buf b;
	int i, watching = Game_wind && Watch.state == WS_WATCHING && (Game_mode & GM_MULTI) && !Ctl.close_game;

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
	if (watching)
	{
		put(&b, ",\"game\":{\"name\":");
		put_str(&b, Netgame.game_name, NETGAME_NAME_LEN);
		put(&b, ",\"mission\":");
		put_str(&b, Netgame.mission_title, MISSION_NAME_LEN);
		putf(&b, ",\"level\":%d", Current_level_num);
		putf(&b, ",\"mode\":%d", Netgame.gamemode);
		putf(&b, ",\"teams\":%d", (Game_mode & GM_TEAM) ? 1 : 0);
		put(&b, "}");
		putf(&b, ",\"following\":%d", is_observing_player() ? Current_obs_player : -1);
		putf(&b, ",\"third\":%d", Obs_at_distance ? 1 : 0);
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
			putf(&b, ",\"playing\":%d", Players[i].connected == CONNECT_PLAYING ? 1 : 0);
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
		Ctl.close_game = 1;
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

static void ctl_command(char *cmd)
{
	int len = (int)strlen(cmd);

	while (len && (cmd[len - 1] == '\n' || cmd[len - 1] == '\r' || cmd[len - 1] == ' '))
		cmd[--len] = 0;

	if (!strncmp(cmd, "follow ", 7))
	{
		int n = atoi(cmd + 7);

		if (Game_wind && is_observer() && n >= 0 && n < N_players && n < MAX_PLAYERS && Players[n].connected == CONNECT_PLAYING)
		{
			set_obs(n);
			Look.p = Look.h = 0;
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
			// Into the game's own input, as if typed in its window (the app's overlay has the keyboard)
			SDL_Event e;

			memset(&e, 0, sizeof(e));
			e.type = down ? SDL_KEYDOWN : SDL_KEYUP;
			e.key.state = down ? SDL_PRESSED : SDL_RELEASED;
			e.key.keysym.sym = key_properties[code].sym;
			SDL_PushEvent(&e);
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
		else if (sscanf(cmd + 6, "%d %d", &dx, &dy) == 2 && Game_wind && window_get_front() == Game_wind && is_observer())
		{
			PlayerCfg.ControlType |= CONTROL_USING_MOUSE; // a keyboard or joystick pilot still gets mouse look
			mouse_inject_motion(dx < -2000 ? -2000 : dx > 2000 ? 2000 : dx, dy < -2000 ? -2000 : dy > 2000 ? 2000 : dy);
		}
	}
	else if (!strncmp(cmd, "join ", 5))
		ctl_join(cmd + 5);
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
	if (now >= Ctl.last_sent + CTL_INTERVAL || now < Ctl.last_sent)
	{
		ctl_send_state();
		Ctl.last_sent = now;
	}
}

void watch_frame(void)
{
	ctl_tick();
	look_frame();
	apply_size();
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
			if (GameArg.MplWatchControl > 0)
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
	set_status("Looking for games to watch...", "                                ", "Esc: quit");
	Watch.state = WS_IDLE;
	Game_mode = GM_GAME_OVER;
	newmenu_do3("WATCH", NULL, 3, Watch.items, watch_handler, NULL, 0, NULL);
}

void watch_turned_away(void)
{
	Watch.turned_away = 1;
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

#endif
