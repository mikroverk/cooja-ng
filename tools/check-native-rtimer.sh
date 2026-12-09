#!/bin/bash
#
# Late rtimers on a native (TARGET=cooja) node.  Builds
# firmware/src/cooja-rtimer-late against a Contiki-NG checkout and runs it:
#
#   - an rtimer that falls due while an rtimer callback busy-waits must run
#     once the callback returns, and simulated time must keep moving;
#   - an rtimer set to a time that has passed must run at the current time
#     (never with the clock moved back to it), also when the process thread
#     busy-waits next.
#
# Before the fix, the first case stopped simulated time for good (the mote
# was woken at the same instant forever) and so did the second.  The node
# prints "Late rtimer test OK" when all three are right.  The run is done
# twice and the two consoles must be identical.
#
# Firmware with contiki-ng#3353 never exports a late rtimer, and the
# simulator's handling of one is then not exercised: the check still passes
# and says so.
#
# A livelock never returns to the runner's loop, where --wall-timeout is
# checked, so each run is killed after LIMIT seconds of wall time.
#
# Usage: tools/check-native-rtimer.sh      (RUNNER=..., CONTIKI_DIR=...)
#   CONTIKI_DIR resolution: env variable -> csim.conf -> ../contiki-ng
#
set -u
cd "$(dirname "$0")/.."
CSIM_DIR=$PWD
RUNNER=${RUNNER:-./build/test_runner}
LIMIT=${LIMIT:-60}

if [ -z "${CONTIKI_DIR:-}" ]; then
    CONTIKI_DIR=$(grep -s '^CONTIKI_DIR=' csim.conf | cut -d= -f2-)
fi
CONTIKI_DIR=${CONTIKI_DIR:-$CSIM_DIR/../contiki-ng}
if [ ! -f "$CONTIKI_DIR/Makefile.include" ]; then
    echo "check-native-rtimer: Contiki-NG not found at $CONTIKI_DIR (set CONTIKI_DIR)"
    exit 2
fi
CONTIKI_DIR=$(cd "$CONTIKI_DIR" && pwd)

TMP=$(mktemp -d "${TMPDIR:-/tmp}/csim-native-rtimer.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

cp firmware/src/cooja-rtimer-late/node.c firmware/src/cooja-rtimer-late/Makefile "$TMP/"
if ! make -C "$TMP" TARGET=cooja CONTIKI="$CONTIKI_DIR" node.cooja \
        > "$TMP/build.log" 2>&1; then
    tail -20 "$TMP/build.log"
    echo "check-native-rtimer: FAIL: firmware build"
    exit 1
fi

cat > "$TMP/late.json" <<JSON
{
  "title": "late rtimers on a native node",
  "timeout_ms": 10000,
  "nodes": [ { "firmware": "$TMP/build/cooja/node.cooja", "id": 1 } ],
  "test": { "steps": [ { "wait": "Late rtimer test OK" } ] }
}
JSON

# Run "$@" and return its exit status, or 124 if it outlives LIMIT.
bounded() {
    "$@" &
    local pid=$!
    ( sleep "$LIMIT"; kill -9 "$pid" 2>/dev/null ) &
    local watcher=$!
    wait "$pid"
    local rc=$?
    pkill -P "$watcher" sleep 2>/dev/null
    kill "$watcher" 2>/dev/null
    wait "$watcher" 2>/dev/null
    [ "$rc" -eq 137 ] && rc=124
    return "$rc"
}

failed=0
for run in 1 2; do
    log="$TMP/run$run.log"
    CSIM_NATIVE_RTIMER_TRACE=1 bounded "$RUNNER" test "$TMP/late.json" \
        --wall-timeout 30s > "$log" 2>&1
    rc=$?
    if [ "$rc" -eq 124 ] || [ "$rc" -eq 6 ]; then
        echo "  FAIL run $run: simulated time stopped (livelock, exit $rc)"
        grep -m3 "native-rtimer" "$log"
        failed=$((failed + 1))
    elif [ "$rc" -ne 0 ]; then
        echo "  FAIL run $run: exit $rc"
        grep -E "RtimerLate|TEST" "$log" | head -8
        failed=$((failed + 1))
    else
        echo "  ok   run $run: $(grep -c 'RtimerLate.*: ok' "$log") of 3 cases"
    fi
done

if [ "$failed" -eq 0 ]; then
    if ! diff <(grep "Node 1" "$TMP/run1.log") <(grep "Node 1" "$TMP/run2.log") \
            > "$TMP/diff.txt"; then
        echo "  FAIL the two runs differ:"
        head -10 "$TMP/diff.txt"
        failed=$((failed + 1))
    fi
fi

if [ "$failed" -ne 0 ]; then
    echo "check-native-rtimer: FAIL"
    exit 1
fi
overdue=$(grep -c "is overdue; runs now" "$TMP/run1.log")
passed=$(grep -c "was passed up" "$TMP/run1.log")
if [ "$overdue" -eq 0 ] && [ "$passed" -eq 0 ]; then
    echo "  (this firmware runs late rtimers itself: the simulator's handling was not exercised)"
else
    echo "  late rtimers moved to the current time: $overdue, passed up during a busy-wait: $passed"
fi
echo "check-native-rtimer: OK"
