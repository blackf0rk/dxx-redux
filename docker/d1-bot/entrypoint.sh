#!/bin/sh
# Starts the bot's game: the pilot's files in /config (made from the template the first time, under CALLSIGN), the
# missions in /data/missions linked in, and the game hosted with the settings in the environment.
set -e

if [ ! -f /data/DESCENT.HOG ] && [ ! -f /data/descent.hog ]; then
	echo "d1-bot: no DESCENT.HOG in /data: mount the folder with the game's files (DESCENT.HOG, DESCENT.PIG, missions/)" >&2
	exit 1
fi

CALLSIGN=$(echo "$CALLSIGN" | tr 'A-Z' 'a-z' | cut -c1-8)
mkdir -p /config/missions /config/demos
for ext in plr plx ngp; do
	[ -f "/config/$CALLSIGN.$ext" ] || cp "/opt/d1-bot/pilot/pilot.$ext" "/config/$CALLSIGN.$ext"
done
[ -f /config/descent.cfg ] || sed "s/^LastPlayer=.*/LastPlayer=$CALLSIGN/" /opt/d1-bot/pilot/descent.cfg > /config/descent.cfg

# The missions (a .hog and .msn each), from the game files' missions/ folder (or loose in /data)
for f in /data/missions/* /data/*.msn /data/*.MSN; do
	[ -f "$f" ] || continue
	case "$f" in */DESCENT.*|*/descent.*) continue ;; esac
	ln -sf "$f" "/config/missions/$(basename "$f")"
done
for f in /data/*.msn /data/*.MSN; do
	[ -f "$f" ] || continue
	base=${f%.*}
	for h in "$base.hog" "$base.HOG"; do [ -f "$h" ] && ln -sf "$h" "/config/missions/$(basename "$h")"; done
done

set -- -nosound -nomusic -nodmdb -hogdir /data -userdir /config -pilot "$CALLSIGN" \
	-autohost -automission "$MISSION" -udp_myport "$PORT" -bot "$SKILL" \
	-autohost_name "$GAME_NAME" -autohost_players "$MAX_PLAYERS" -autohost_observers "$OBSERVERS" \
	-tracker_hostaddr "$TRACKER_HOST" "$@"
[ "$TRACKER" = "1" ] && set -- "$@" -autohost_track

echo "d1-bot: hosting \"$GAME_NAME\" ($MISSION, skill $SKILL, $MAX_PLAYERS players, $OBSERVERS observers) on UDP $PORT as $CALLSIGN"
[ -n "$BOT_LOG" ] && export BOT_LOG || unset BOT_LOG
exec /usr/local/bin/d1x-redux "$@"
