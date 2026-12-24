#!/bin/bash
# Starts S1 to S4 and restarts any server that crashes or stops answering.
#
#   scripts/monitor.sh start | stop | status | run
#
# "run" stays in the foreground. "start" runs it in the background.
# Settings: DFS_PORT_BASE (default 5000), DFS_BIN, DFS_LOGS, DFS_CHECK_SECONDS.

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="${DFS_BIN:-$ROOT/bin}"
LOGS="${DFS_LOGS:-$ROOT/logs}"
BASE="${DFS_PORT_BASE:-5000}"
CHECK_SECONDS="${DFS_CHECK_SECONDS:-0.2}"
PING_EVERY=10      # ask for a sign of life on every tenth check
MISSES_ALLOWED=2   # a busy server may miss this many in a row
QUICK_CRASHES=5    # after this many quick crashes in a row, wait longer between tries
MONITOR_PID="$LOGS/monitor.pid"
SERVERS="2 3 4 1"
mkdir -p "$LOGS"

note() { echo "$(date '+%Y-%m-%d %H:%M:%S') $1" >> "$LOGS/monitor.log"; }

launch() {
    local n=$1
    if [ "$n" = 1 ]; then
        "$BIN/S1" $((BASE + 1)) 127.0.0.1 $((BASE + 2)) 127.0.0.1 $((BASE + 3)) 127.0.0.1 $((BASE + 4)) >> "$LOGS/s1.log" 2>&1 &
    else
        "$BIN/S$n" $((BASE + n)) >> "$LOGS/s$n.log" 2>&1 &
    fi
    eval "pid_$n=$!"
    echo $! > "$LOGS/s$n.pid"
    eval "started_$n=$SECONDS; misses_$n=0"
}

# Counts crashes within two seconds of starting, so a server that cannot start
# at all is tried again every five seconds instead of five times a second.
may_launch() {
    local n=$1 started quick
    eval "started=\$started_$n; quick=\${quick_$n:-0}"
    if [ "$quick" -ge "$QUICK_CRASHES" ]; then
        [ $((SECONDS - started)) -ge 5 ]
        return
    fi
    if [ $((SECONDS - started)) -lt 2 ]; then quick=$((quick + 1)); else quick=0; fi
    eval "quick_$n=$quick"
    [ "$quick" -lt "$QUICK_CRASHES" ] || note "S$n keeps stopping. Trying every five seconds. See $LOGS/s$n.log"
    return 0
}

# Asks a server "PING" and waits up to two seconds for "OK".
answers() {
    local reply=""
    { exec 3<>"/dev/tcp/127.0.0.1/$((BASE + $1))"; } 2>/dev/null || return 1
    echo PING >&3
    read -r -t 2 reply <&3
    exec 3>&-
    [ "$reply" = OK ]
}

monitor_running() { [ -f "$MONITOR_PID" ] && kill -0 "$(cat "$MONITOR_PID")" 2>/dev/null; }

shut_down() {
    trap - TERM INT
    for n in $SERVERS; do
        eval "kill \$pid_$n" 2>/dev/null
        rm -f "$LOGS/s$n.pid"
    done
    rm -f "$MONITOR_PID"
    note "stopped"
    exit 0
}

run() {
    if monitor_running; then
        echo "The monitor is already running."
        exit 1
    fi
    echo $$ > "$MONITOR_PID"
    trap shut_down TERM INT
    note "started"
    for n in $SERVERS; do launch "$n"; done
    local round=0 pid misses
    while true; do
        sleep "$CHECK_SECONDS"
        round=$((round + 1))
        for n in $SERVERS; do
            eval "pid=\$pid_$n"
            if ! kill -0 "$pid" 2>/dev/null; then
                wait "$pid" 2>/dev/null
                may_launch "$n" || continue
                launch "$n"
                note "S$n had stopped and was restarted"
            elif [ $((round % PING_EVERY)) = 0 ]; then
                if answers "$n"; then eval "misses_$n=0; quick_$n=0"; continue; fi
                eval "misses=\$((misses_$n + 1)); misses_$n=\$misses"
                [ "$misses" -gt "$MISSES_ALLOWED" ] || continue
                kill -9 "$pid" 2>/dev/null
                wait "$pid" 2>/dev/null
                launch "$n"
                note "S$n was not answering and was restarted"
            fi
        done
    done
}

case "${1:-}" in
    run) run ;;
    start)
        if monitor_running; then echo "Already running."; exit 0; fi
        nohup "$0" run > /dev/null 2>&1 &
        for _ in 1 2 3 4 5 6 7 8 9 10; do
            sleep 0.3
            if answers 1 && answers 2 && answers 3 && answers 4; then echo "All four servers are running."; exit 0; fi
        done
        echo "Some servers did not start. See $LOGS."
        exit 1 ;;
    stop)
        if monitor_running; then kill "$(cat "$MONITOR_PID")" && echo "Stopped."; else echo "Not running."; fi ;;
    status)
        for n in 1 2 3 4; do
            if answers "$n"; then echo "S$n on port $((BASE + n)): running"; else echo "S$n on port $((BASE + n)): not answering"; fi
        done ;;
    *) echo "Usage: $0 start | stop | status | run"; exit 1 ;;
esac
