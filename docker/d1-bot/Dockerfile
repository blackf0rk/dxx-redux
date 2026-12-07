# A Descent 1 computer opponent hosting a game for anyone: the bot (d1/main/bot.c) flies the host's ship, waits in
# the lobby for a pilot to join, and fights them; observers can watch. Headless (no screen, no sound).
#
# Build from the repository's root:
#   docker build -f docker/d1-bot/Dockerfile -t d1-bot .
# Run (the game files in /data: DESCENT.HOG, DESCENT.PIG, and missions/ with the mission's .hog and .msn):
#   docker run -d --name d1-bot -p 42424:42424/udp -v /path/to/descent:/data:ro -v /path/to/config:/config d1-bot
# Settings: the environment variables below (see docker/d1-bot/README.md).

FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential cmake ninja-build pkg-config \
        libsdl1.2-dev libphysfs-dev libpng-dev libx11-dev \
    && rm -rf /var/lib/apt/lists/*
COPY d1 /src/d1
RUN cmake -S /src/d1 -B /build -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DOPENGL=OFF -DOPENGLMERGE=OFF -DSDLMIXER=OFF -DDMDB=OFF \
    && cmake --build /build

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends \
        libsdl1.2debian libphysfs1 libpng16-16 libx11-6 \
    && rm -rf /var/lib/apt/lists/*
COPY --from=build /build/main/d1x-redux /usr/local/bin/d1x-redux
COPY docker/d1-bot/pilot /opt/d1-bot/pilot
COPY docker/d1-bot/entrypoint.sh /usr/local/bin/entrypoint.sh
RUN sed -i 's/\r$//' /usr/local/bin/entrypoint.sh && chmod +x /usr/local/bin/entrypoint.sh

ENV SDL_VIDEODRIVER=dummy \
    SDL_AUDIODRIVER=dummy \
    GAME_NAME="Beat the Bot" \
    MISSION=logic \
    SKILL=5 \
    CALLSIGN=bot \
    MAX_PLAYERS=2 \
    OBSERVERS=4 \
    PORT=42424 \
    TRACKER=1 \
    TRACKER_HOST=retro-tracker.game-server.cc \
    BOT_LOG=

EXPOSE 42424/udp
VOLUME ["/data", "/config"]
ENTRYPOINT ["/usr/local/bin/entrypoint.sh"]
