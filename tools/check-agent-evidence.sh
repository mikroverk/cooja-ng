#!/usr/bin/env bash
# check-agent-evidence.sh — does `test --run-dir` leave the evidence the
# agent-sim protocol asks for, for every way a run can end?
#
# Records the four run kinds of docs/design/agent-plan.md from
# configs/chain-4node-sky.yaml:
#
#   pass         the scenario as it is                          exit 0
#   fail         a validator that cannot match                  exit 1
#   config       a medium nobody registered: result.json only   exit 2
#   wall         --wall-timeout with an action still pending    exit 6
#
# then asserts the exit codes, that a finished run directory is refused without
# --overwrite, and that two pass runs write a byte-identical events.ndjson.
# With the protocol repository at hand, its conformance checker is run on every
# directory as well:
#
#   AGENT_SIM_PROTOCOL=~/work/agent-sim-protocol tools/check-agent-evidence.sh
#   KEEP=1 tools/check-agent-evidence.sh         # keep the run directories
#
# Exit 0 = all as specified, 1 = a check failed, 2 = usage/build error.

set -u
cd "$(dirname "$0")/.."

RUNNER=build/test_runner
BASE=configs/chain-4node-sky.yaml
if [ ! -x "$RUNNER" ]; then
    echo "error: $RUNNER not built. Run 'make' first." >&2
    exit 2
fi

OUT="${TMPDIR:-/tmp}/csim-agent-evidence.$$"
mkdir -p "$OUT"
[ -n "${KEEP:-}" ] || trap 'rm -rf "$OUT"' EXIT
failures=0
fail() { echo "  FAIL  $*"; failures=$((failures + 1)); }

sed -e 's/^timeout_ms: .*/timeout_ms: 20000/' \
    -e 's/"Received response", node: 4/"no such line is ever printed", node: 4/' \
    "$BASE" > "$OUT/fail.yaml"
sed -e 's/type: udgm/type: no-such-medium/' "$BASE" > "$OUT/config.yaml"
awk '{ print } /^test:/ {
    print "  actions:"
    print "    - { at_ms: 2000, type: move, node: 4, x: 140.0, y: 5.0 }"
    print "    - { at_ms: 170000, type: remove, node: 3 }" }' "$BASE" > "$OUT/wall.yaml"

run() {   # name expected-exit runner-args...
    local name=$1 want=$2; shift 2
    "$RUNNER" test "$@" --run-dir "$OUT/$name" > "$OUT/$name.log" 2>&1
    local got=$?
    if [ "$got" -eq "$want" ]; then echo "  ok    $name (exit $got)"
    else fail "$name: exit $got, expected $want (log: $OUT/$name.log)"; fi
    [ -f "$OUT/$name/result.json" ] || fail "$name: no result.json"
}

echo "=== agent evidence: four run kinds from $BASE"
run pass   0 "$BASE"
run pass2  0 "$BASE"
run fail   1 "$OUT/fail.yaml"
run config 2 "$OUT/config.yaml"
run wall   6 "$OUT/wall.yaml" --wall-timeout 250ms

cmp -s "$OUT/pass/events.ndjson" "$OUT/pass2/events.ndjson" \
    && echo "  ok    events.ndjson identical across two runs" \
    || fail "events.ndjson differs between two runs of one seed"
[ ! -e "$OUT/config/events.ndjson" ] \
    && echo "  ok    a run that never started has no events" \
    || fail "config: events.ndjson exists for a run that never started"
grep -q 'applied: false' "$OUT/wall/scenario.replay.yaml" \
    && echo "  ok    the pending action is recorded as not applied" \
    || fail "wall: no 'applied: false' action in scenario.replay.yaml"

"$RUNNER" test "$BASE" --run-dir "$OUT/pass" > "$OUT/refuse.log" 2>&1
[ $? -eq 2 ] && echo "  ok    a finished run directory is refused without --overwrite" \
             || fail "a finished run directory was overwritten without --overwrite"

if [ -n "${AGENT_SIM_PROTOCOL:-}" ]; then
    for d in pass fail config wall; do
        if (cd "$AGENT_SIM_PROTOCOL" &&
            uv run python conformance/check.py run-dir "$OUT/$d") > "$OUT/$d.check" 2>&1
        then echo "  ok    conformance: $d"
        else fail "conformance: $d"; sed 's/^/        /' "$OUT/$d.check"; fi
    done
else
    echo "  skip  conformance checker (set AGENT_SIM_PROTOCOL to the protocol repository)"
fi

if [ "$failures" -eq 0 ]; then echo "check-agent-evidence: OK"; exit 0; fi
echo "check-agent-evidence: $failures check(s) failed"
exit 1
