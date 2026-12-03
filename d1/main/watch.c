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
	if (Watch.have_direct)
		net_udp_request_game_info(Watch.direct, 1);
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
		if (Watch.num_games)
			snprintf(text, sizeof(text), "None of %d game%s let us in.", Watch.num_games, Watch.num_games == 1 ? "" : "s");
		else
			snprintf(text, sizeof(text), "No games to watch right now.");
		set_status(text, "Hosts must allow observers.", "Esc: quit");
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
