#!/bin/bash
# Distributed under GPLv3 only as specified in repository's root LICENSE file

# Wrapper for the aaos.service systemd unit. Starts the AAServer headunit
# stack inside the user's Wayland session:
#   - AAServer: listens for the phone, creates the ./socket descriptor,
#     consumes /tmp/aacs_mixer for video
#   - aacsscreencast: captures the current desktop via wlr-screencopy on its
#     own cadence and feeds it to /tmp/aacs_mixer
#   - GetEvents: connects to ./socket and turns touch events into uinput
#     (root required for /dev/uinput, hence sudo)

AACS_HOME=/home/example_user/AACS
BUILD=$AACS_HOME/build
AASERVER_DIR=$BUILD/AAServer
SCRIPTS=$AACS_HOME/scripts
GETEVENTS=$BUILD/GetEvents/GetEvents

# --- session environment ----------------------------------------------
export USER=example_user
export HOME=/home/example_user
export XDG_RUNTIME_DIR=/run/user/1000
export WAYLAND_DISPLAY=wayland-0
export DISPLAY=:0
export DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/1000/bus

cleanup() {
    trap - TERM INT
    kill $(jobs -p) 2>/dev/null
    wait 2>/dev/null
}
trap cleanup TERM INT

# --- AAServer ----------------------------------------------------------
# AACS_AUDIO turns on host-audio streaming to the car. Unset (the default)
# keeps AAServer exactly as it was. Set it to "monitor" to capture whatever
# the desktop plays through the default PipeWire sink, or to a node name/id to
# capture one specific sink:
#     AACS_AUDIO=monitor systemctl restart aaos
AUDIO_ARGS=()
if [ -n "$AACS_AUDIO" ]; then
    AUDIO_ARGS=(--audio "$AACS_AUDIO")
fi

# AACS_NAVIGATION turns on forwarding of Pure Maps turn-by-turn navigation to
# the head unit over the Android Auto navigation channel.  AAServer runs as
# root (for the USB gadget) but the desktop session bus refuses uid 0, so a
# small user-session helper (PmNavigatorBridge) reads Pure Maps and republishes
# snapshots on a unix socket that AAServer reads.
#     AACS_NAVIGATION=1 systemctl restart aaos
NAV_SOCK=/tmp/aacs-nav.sock
NAV_ARGS=()
if [ -n "$AACS_NAVIGATION" ]; then
    NAV_ARGS=(--navigation --navigation-socket "$NAV_SOCK")
fi

# --- PmNavigatorBridge (as the desktop user) ---------------------------
# Reads Pure Maps over the session bus (uid 1000, which the bus accepts) and
# publishes snapshots on NAV_SOCK for root's AAServer. Restarted on exit so a
# crashed/never-started helper cannot wedge navigation.  This script normally
# runs as the desktop user (aaos.service is a --user unit), so the bridge is
# started directly; when the script is started as root instead, drop to example_user.
if [ -n "$AACS_NAVIGATION" ]; then
    NAV_RUN=()
    if [ "$(id -u)" -eq 0 ]; then
        NAV_RUN=(runuser -u example_user --)
    fi
    (
        while true; do
            "${NAV_RUN[@]}" env XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" \
                DBUS_SESSION_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS" \
                "$BUILD/PmNavigatorBridge/PmNavigatorBridge" --socket "$NAV_SOCK"
            sleep 2
        done
    ) &
fi

# PipeWire belongs to the user session, but AAServer runs under sudo, which
# drops XDG_RUNTIME_DIR and therefore leaves it with no PipeWire to talk to
# (the audio tap then builds a node that never reaches PLAYING and no buffer
# is ever delivered). The session manager needs the runtime dir to find the
# daemon's socket; PIPEWIRE_RUNTIME_DIR alone does not make PipeWire usable.
(
    cd "$AASERVER_DIR"
    while true; do
        rm -f socket
        sudo env XDG_RUNTIME_DIR="$XDG_RUNTIME_DIR" \
            DBUS_SESSION_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS" \
            ./AAServer --gps /tmp/aas-gps \
            --gps-log /home/example_user/aacs-gps.log "${AUDIO_ARGS[@]}" \
            "${NAV_ARGS[@]}"
        sleep 1
    done
) &

# --- GetEvents (needs the AAServer socket to exist first) --------------
(
    while [ ! -S "$AASERVER_DIR/socket" ]; do sleep 1; done
    cd "$AASERVER_DIR"
    while true; do
        sudo "$GETEVENTS" ./socket --headunit 1920x720 --display 1280x480
        sleep 3
    done
) &

# --- screencast (Wayland output capture) ------------------------------------
# aacsscreencast captures the desktop directly via wlr-screencopy on its own
# cadence (30 fps), so:
#   - a static desktop still yields fresh captures, so the headunit is never
#     frozen on a stale frame after an application is closed;
#   - there is no xdg-desktop-portal/PipeWire stream that can wedge, leak
#     nodes, or silently stop delivering frames.
# It exits on a stuck capture and this loop restarts it.
(
    while [ ! -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]; do sleep 1; done
    while true; do
        "$BUILD/Screencast/aacsscreencast"
        sleep 2
    done
) &

# --- geoclue watchdog ---------------------------------------------------
# geoclue's network-NMEA source busy-loops at high CPU when the peer of its
# unix socket (/var/run/gps-share.sock, i.e. AAServer) disconnects. Watch
# for a sustained CPU spike and restart the systemd unit so it reconnects
# cleanly. A single sample can trip on a transient blip, so require three
# consecutive 5s windows at >=50% of a core before bouncing it.
(
    CLK_TCK=$(getconf CLK_TCK 2>/dev/null || echo 100)
    threshold=$(( CLK_TCK * 5 / 2 ))
    while true; do
        pid=$(pgrep -f '^/usr/libexec/geoclue$' | head -n 1)
        if [ -z "$pid" ] || [ ! -r "/proc/$pid/stat" ]; then
            sleep 5
            continue
        fi
        spins=0
        for i in 1 2 3; do
            prev=$(awk '{print $14 + $15}' "/proc/$pid/stat" 2>/dev/null)
            sleep 5
            [ -r "/proc/$pid/stat" ] || break
            cur=$(awk '{print $14 + $15}' "/proc/$pid/stat" 2>/dev/null)
            [ "$prev" -eq "$prev" ] 2>/dev/null || break
            [ "$cur" -eq "$cur" ] 2>/dev/null || break
            delta=$(( cur - prev ))
            if [ "$delta" -ge "$threshold" ]; then
                spins=$(( spins + 1 ))
            else
                break
            fi
        done
        if [ "$spins" -eq 3 ]; then
            echo "geoclue stuck in a CPU loop, restarting"
            sudo systemctl restart geoclue
            sleep 15
        fi
        sleep 5
    done
) &

wait
