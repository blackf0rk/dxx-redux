# d1-bot: a Descent 1 bot hosting a public game

A headless build of this fork whose host ship is flown by the bot (`d1/main/bot.c`). It hosts a game (listed on the
DXX Retro Tracker by default), waits in the lobby for a pilot to join, starts the level, and fights them. Observers
can watch. When the game ends, it hosts a new one.

## Build

From the repository's root:

```sh
docker build -f docker/d1-bot/Dockerfile -t d1-bot .
```

## Game files (`/data`, read-only)

- `DESCENT.HOG`, `DESCENT.PIG`: from a copy of Descent 1 (registered, v1.4 or later).
- `missions/<name>.hog` and `missions/<name>.msn` for the mission it hosts (e.g. `logic.hog`, `logic.msn`).

## Settings (environment)

| Variable | Default | |
|---|---|---|
| `GAME_NAME` | `Beat the Bot` | the name in the games list (15 characters at most) |
| `MISSION` | `logic` | the mission's file name, without `.msn` |
| `SKILL` | `5` | the bot's skill, 1 to 5 |
| `CALLSIGN` | `bot` | the bot's callsign (8 characters at most) |
| `MAX_PLAYERS` | `2` | 2 for a duel |
| `OBSERVERS` | `4` | room for this many watching |
| `PORT` | `42424` | the game's UDP port (publish the same one) |
| `TRACKER` | `1` | 1: list it on the tracker; 0: LAN only |
| `TRACKER_HOST` | `retro-tracker.game-server.cc` | |
| `BOT_LOG` | (none) | a file (e.g. `/config/bot.log`): what the bot makes of things, a line a second, and `<file>.fire` |

Other game settings (difficulty, packets per second, allowed items) are in `/config/<callsign>.ngp`, made from the
template the first time.

## Run

```sh
docker run -d --name d1-bot --restart unless-stopped -p 42424:42424/udp \
  -v /mnt/user/appdata/d1-bot/data:/data:ro -v /mnt/user/appdata/d1-bot/config:/config d1-bot
```

For the tracker to list it, UDP 42424 must reach the container from outside: forward it on the router to the
Docker host. The log says `tracker: game listed` once the tracker has checked it, or
`tracker: no answer from ...` if it couldn't.
