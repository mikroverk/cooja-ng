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
# --overwrite, that two pass runs write a byte-identical events.ndjson, that
# the pass run's result.json carries the scenario's log-convention metrics
# (app_delivery, app_latency) and time in state, and that --seeds writes an
# aggregate whose verdict follows every seed (pass over two seeds of the
# scenario, fail over two seeds of the failing one).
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
METRICS=configs/chain-4node-sky-metrics.yaml   # BASE plus test.metrics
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
run metrics 0 "$METRICS"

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

# Metrics (agent-sim M4): time in state on every run, the scenario's
# log-convention metrics with their definitions, and consistent sums.
if python3 - "$OUT/metrics/result.json" <<'PY' > "$OUT/metrics.check" 2>&1
import json, sys
r = json.load(open(sys.argv[1])); m = r["metrics"]
for k in ("radio_time_in_state", "radio_duty_cycle", "cpu_time_in_state", "app_delivery", "app_latency"):
    assert k in m and m[k].get("definition"), f"missing metric {k}"
for n, v in m["radio_time_in_state"]["value"].items():
    assert sum(v.values()) > 0, f"node {n}: no radio time"
d = m["app_delivery"]["value"]["1"]
assert set(d) == {"2", "3", "4"}, f"delivery sources {list(d)}: every client should resolve to its node"
assert all(x["pdr"] == 1.0 and x["lost"] == 0 for x in d.values()), d
l = m["app_latency"]["value"]["1"]
assert all(l[s]["matched"] == l[s]["sent"] > 0 for s in ("2", "3", "4")), l
assert l["2"]["p50"] < l["3"]["p50"] < l["4"]["p50"], "latency should grow with the hop count"
assert m["app_latency"]["unmatched_receives"] == 0 and m["app_latency"]["ambiguous_receives"] == 0
print("ok")
PY
then echo "  ok    metrics: time in state, app_delivery and app_latency as defined"
else fail "metrics"; sed 's/^/        /' "$OUT/metrics.check"; fi

# Seeds: one directory per seed, an aggregate that follows every seed.
"$RUNNER" test "$METRICS" --seeds 1,2 --run-dir "$OUT/seeds-pass" > "$OUT/seeds-pass.log" 2>&1
[ $? -eq 0 ] && echo "  ok    seeds-pass (exit 0)" || fail "seeds-pass: exit $? (log: $OUT/seeds-pass.log)"
"$RUNNER" test "$OUT/fail.yaml" --seeds 1,2 --run-dir "$OUT/seeds-fail" > "$OUT/seeds-fail.log" 2>&1
[ $? -eq 1 ] && echo "  ok    seeds-fail (exit 1)" || fail "seeds-fail: exit $? (log: $OUT/seeds-fail.log)"
if python3 - "$OUT/seeds-pass/aggregate.json" "$OUT/seeds-fail/aggregate.json" <<'PY' > "$OUT/seeds.check" 2>&1
import json, sys, os
p = json.load(open(sys.argv[1])); f = json.load(open(sys.argv[2]))
assert p["verdict"] == "pass" and p["exit_code"] == 0 and [s["seed"] for s in p["seeds"]] == [1, 2], p["seeds"]
assert f["verdict"] == "fail" and f["exit_code"] == 1 and all(s["verdict"] == "fail" for s in f["seeds"]), f["seeds"]
for a in (p, f):
    for s in a["seeds"]:
        assert os.path.isfile(os.path.join(os.path.dirname(sys.argv[1] if a is p else sys.argv[2]), s["run_dir"], "result.json")), s
v = p["metrics"]["app_delivery"]["value"]["1"]["4"]["pdr"]
assert v["per_seed"] == [1.0, 1.0] and v["min"] == v["max"] == v["mean"] == 1.0, v
assert len(p["metrics"]["radio_duty_cycle"]["value"]["1"]["per_seed"]) == 2
print("ok")
PY
then echo "  ok    aggregate.json: verdict follows every seed, metrics per seed and aggregated"
else fail "aggregate.json"; sed 's/^/        /' "$OUT/seeds.check"; fi
"$RUNNER" test "$METRICS" --seeds 1,2 --run-dir "$OUT/seeds-pass" > "$OUT/seeds-refuse.log" 2>&1
[ $? -eq 2 ] && echo "  ok    a finished seeds directory is refused without --overwrite" \
             || fail "a finished seeds directory was reused without --overwrite"

if [ -n "${AGENT_SIM_PROTOCOL:-}" ]; then
    for d in pass fail config wall metrics; do
        if (cd "$AGENT_SIM_PROTOCOL" &&
            uv run python conformance/check.py run-dir "$OUT/$d") > "$OUT/$d.check" 2>&1
        then echo "  ok    conformance: $d"
        else fail "conformance: $d"; sed 's/^/        /' "$OUT/$d.check"; fi
    done
    for d in seeds-pass seeds-fail; do
        if (cd "$AGENT_SIM_PROTOCOL" &&
            uv run python conformance/check.py aggregate "$OUT/$d") > "$OUT/$d.check" 2>&1
        then echo "  ok    conformance: $d"
        else fail "conformance: $d"; sed 's/^/        /' "$OUT/$d.check"; fi
    done
else
    echo "  skip  conformance checker (set AGENT_SIM_PROTOCOL to the protocol repository)"
fi

if [ "$failures" -eq 0 ]; then echo "check-agent-evidence: OK"; exit 0; fi
echo "check-agent-evidence: $failures check(s) failed"
exit 1
