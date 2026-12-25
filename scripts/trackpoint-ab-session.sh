#!/bin/bash
set -euo pipefail

PROCESS="macOS-trackpoint-scroll"
KEY="$HOME/Desktop/TrackPoint-InProcess-AB-$(date +%Y%m%d-%H%M%S).txt"
PID="$(pgrep -x "$PROCESS" | head -n 1 || true)"

if [ -z "$PID" ]; then
    echo "TrackPoint process not found. Install/start the A/B build first."
    exit 1
fi

if ! kill -0 "$PID" 2>/dev/null; then
    echo "TrackPoint process is not running."
    exit 1
fi

# The A/B build always starts in the original main scheduler mode.
CURRENT="main"
ROUND=0
umask 077
: > "$KEY"

switch_to() {
    local target="$1"
    if [ "$target" = "$CURRENT" ]; then
        return 0
    fi

    kill -USR1 "$PID"
    CURRENT="$target"

    # Allow the signal pipe to wake the main CFRunLoop. No process restart.
    sleep 0.05
}

while true; do
    ROUND=$((ROUND + 1))
    R="$(od -An -N1 -tu1 /dev/urandom | tr -d ' ')"

    if [ "$((R % 2))" -eq 0 ]; then
        MAP_A="main"
        MAP_B="experiment"
    else
        MAP_A="experiment"
        MAP_B="main"
    fi

    SEEN_A=0
    SEEN_B=0

    echo ""
    echo "========================================"
    echo "ROUND $ROUND"
    echo "========================================"
    echo "Switch between A and B as often as needed."
    echo "Enter finish when you've compared both."
    echo ""

    while true; do
        read -r -p "Switch to [A/B/finish]: " ACTION
        ACTION="$(printf '%s' "$ACTION" | tr '[:upper:]' '[:lower:]')"

        case "$ACTION" in
            a)
                switch_to "$MAP_A"
                SEEN_A=1
                echo "A active."
                ;;
            b)
                switch_to "$MAP_B"
                SEEN_B=1
                echo "B active."
                ;;
            finish)
                if [ "$SEEN_A" -eq 0 ] || [ "$SEEN_B" -eq 0 ]; then
                    echo "Please compare both A and B first."
                    continue
                fi
                break
                ;;
            *)
                echo "Enter A, B, or finish."
                ;;
        esac
    done

    while true; do
        read -r -p "Which felt smoother? [A/B/tie]: " WINNER
        WINNER="$(printf '%s' "$WINNER" | tr '[:upper:]' '[:lower:]')"
        case "$WINNER" in
            a|b|tie) break ;;
            *) echo "Enter A, B, or tie." ;;
        esac
    done

    printf 'Round %s: A=%s B=%s winner=%s\n' \
        "$ROUND" "$MAP_A" "$MAP_B" "$WINNER" >> "$KEY"

    read -r -p "Another round? [y/n]: " AGAIN
    case "$AGAIN" in
        y|Y) continue ;;
        *) break ;;
    esac
done

# Leave the daemon on main without restarting it.
switch_to main

echo ""
echo "Session complete. Results saved to:"
echo "$KEY"
echo "Main scheduler restored."
