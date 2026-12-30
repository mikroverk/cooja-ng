#!/bin/sh
# check-cngsim.sh — cngsim end to end, from outside the checkout.
#
#   1. One simulation path: for every example and a set of configs, the node
#      console lines and the exit code of `cngsim run X` equal those of
#      `test_runner test X` (cngsim only changes what reaches the terminal).
#   2. The examples run by name from another directory and pass.
#   3. `cngsim new` writes a setup for each template that `cngsim check`
#      accepts and that runs and passes -- up to 16 nodes in every layout,
#      still after it is moved, and with every default taken on a terminal.
#   4. Bad input fails with exit 2 and says why: an unknown command, an
#      unknown example, an image with no board, a duration without a unit,
#      checks that name a node the setup does not have.
#   5. Ctrl-C ends a run with exit 130 and INTERRUPTED, not a failed check.
#      Simulated time stopped at one instant ends it with exit 5 and STALLED,
#      the node named, at the same point every run (CSIM_SPIN_LIMIT=1 makes
#      the first instant with two events count as one).
#   6. The README's platform table matches the board registry: every board
#      `cngsim boards` lists has a row, and every extension a row names loads.
#   7. Zephyr, RIOT and older Zephyr board names load as their board, a near
#      miss is refused with the names it may have meant, and a west build's
#      .config or RIOT's bin/<BOARD>/ picks the board without --board, for
#      that image alone.
#
# Usage: tools/check-cngsim.sh   (after make; run from the repo root)
set -u
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CNGSIM="$ROOT/build/cngsim"
RUNNER="$ROOT/build/test_runner"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/check-cngsim.XXXXXX")
trap 'rm -rf "$WORK"' EXIT
fails=0

ok()   { printf '  ok    %s\n' "$1"; }
bad()  { printf '  FAIL  %s\n' "$1"; fails=$((fails + 1)); }
console() { grep -E '^ +[0-9]+\.[0-9]{3} \[Node ' || true; }
# What cngsim changes on a console line, done to test_runner's lines too:
# the label becomes the node number alone (the runner's "[Node 2/ARM]",
# cngsim's "[Node 2/nrf52840-dk Zephyr]"), and ANSI escapes are rendered as
# cngsim's render_ansi does (cursor left/right, ESC[K and ESC[J erasing to
# the end, from the start or the whole line, other escapes dropped whole --
# ESC ( B, an OSC title to BEL or ESC \ -- and a line of nothing but
# escapes and spaces dropped).
plain() {
    perl -ne '
        chomp;
        next unless /^(\s*\S+ \[Node (\d+))\/[^\]]*\](.*)$/s;
        my ($head, $t) = ("$1]", $3);
        my ($had, $cur, $len, @b) = (0, 0, 0);
        while (length $t) {
            if ($t =~ s/^\e\[([^\x40-\x7e]*)([\x40-\x7e])//) {
                my ($p, $f) = ($1, $2); $had = 1;
                (my $d = $p) =~ s/\D//g; my $n = length($d) ? ($d > 4096 ? 4096 : $d + 0) : 1;
                if ($f eq "D") { $cur = $n >= $cur ? 0 : $cur - $n }
                elsif ($f eq "C") { $cur += $n; $cur = $len if $cur > $len }
                elsif ($f eq "J" || $f eq "K") {
                    my $how = length($d) ? $d + 0 : 0;
                    if ($how == 0) { $len = $cur }
                    elsif ($how == 1) { $b[$_] = " " for 0 .. ($cur < $len ? $cur : $len - 1) }
                    elsif ($how == 2 || ($how == 3 && $f eq "J")) { $b[$_] = " " for 0 .. $cur - 1; $len = $cur }
                }
            } elsif ($t =~ s/^\e\[.*//s || $t =~ s/^\e[\x20-\x2f]+.?//s ||
                     $t =~ s/^\e[\]PX^_][^\x07\e]*(?:\x07|\e\\)?//s || $t =~ s/^\e.?//s) { $had = 1 }
            elsif ($t =~ s/^\x08//) { $had = 1; $cur-- if $cur }
            else { $t =~ s/^(.)//s; $b[$cur++] = $1; $len = $cur if $cur > $len }
        }
        my $r = join "", @b[0 .. $len - 1];
        next if $had && $r =~ /^ *$/;
        print "$head$r\n";'
}
# Examples slow in wall time run only their first CAP_MS here.
# thread-overlay simulates 600 s of six OpenThread nodes, whose main loops
# never sleep: about 15 min of wall time a run on an M-series Mac, more on
# CI, and these steps ran it three times.  Its partition and merge are what
# the site's demo recording checks (tools/record-demos.sh, 240 s, on every
# deploy); here the two binaries only need to agree and the setup to run.
# (Sub-GHz TSCH simulates 400 s too, but at ~280x real time: it runs whole.)
SLOW="thread-overlay" CAP_MS=60000
cap_args() {   # file, what to print for a slow one
    case " $SLOW " in *" $(basename "$1" .yaml) "*) echo "$2" ;; esac
}

echo "== one simulation path (console lines and exit code, cngsim vs test_runner)"
for cfg in "$ROOT"/examples/*.yaml configs/test-rpl-udp-sky.json configs/chain-4node-sky.yaml \
           configs/test-mixed-platform-rpl.yaml configs/test-rpl-udp-cc1352r1-launchpad.yaml \
           configs/cross-level-demo.json; do
    case "$cfg" in *shell-*) continue ;; esac
    name=$(basename "$cfg")
    capr=$(cap_args "$cfg" "-t $CAP_MS") capc=$(cap_args "$cfg" "--duration ${CAP_MS}ms")
    [ -n "$capr" ] && name="$name (first ${CAP_MS} ms)"
    (cd "$ROOT" && "$RUNNER" test "$cfg" $capr 2>/dev/null) > "$WORK/a.out"; ra=$?
    (cd "$ROOT" && "$CNGSIM" run "$cfg" $capc 2>/dev/null) > "$WORK/b.out"; rb=$?
    console < "$WORK/a.out" | plain > "$WORK/a.con"
    console < "$WORK/b.out" | plain > "$WORK/b.con"
    if [ "$ra" != "$rb" ]; then
        bad "$name: exit $rb, test_runner exits $ra"
    elif ! cmp -s "$WORK/a.con" "$WORK/b.con"; then
        bad "$name: console lines differ ($(wc -l < "$WORK/a.con") vs $(wc -l < "$WORK/b.con"))"
    elif [ ! -s "$WORK/a.con" ]; then
        bad "$name: no console lines at all"
    else
        ok "$name ($(wc -l < "$WORK/a.con" | tr -d ' ') lines, exit $ra)"
    fi
done

echo "== examples by name, from another directory"
cd "$WORK" || exit 1
for f in "$ROOT"/examples/*.yaml; do
    name=$(basename "$f" .yaml)
    case "$name" in shell-*) continue ;; esac
    cap=$(cap_args "$f" "--duration ${CAP_MS}ms")
    out=$("$CNGSIM" run "$name" $cap -q 2>&1); rc=$?
    [ -n "$cap" ] && out="$out (the first ${CAP_MS} ms)"
    case "$rc:$out" in
        0:PASSED*|0:DONE*) ok "$name: $out" ;;
        *) bad "$name: exit $rc: $out" ;;
    esac
done
cp "$ROOT/examples/hello-sky.yaml" "$WORK/copied.yaml"
out=$("$CNGSIM" run "$WORK/copied.yaml" -q 2>&1)
case "$out" in *"bundled firmware"*PASSED*) ok "a copied example finds the bundled firmware" ;;
    *) bad "a copied example finds the bundled firmware: $out" ;; esac
"$CNGSIM" run shell-nrf54l15 --script "$ROOT/test/scripts/shell-nrf54l15-cmd.cnsh" >/dev/null 2>&1 \
    && ok "shell-nrf54l15 with a script" || bad "shell-nrf54l15 with a script"

echo "== a console line longer than 256 bytes is kept whole"
# The runner's line buffer held 255 bytes and dropped the rest of a line;
# it holds 1023 now.  A JS mote prints a 608-byte line at 1 ms.
cat > "$WORK/long.js" <<'JS'
var done = false;
function init() { mote.scheduleWakeup(1000000); }
function execute(t_ns) {
  if (done) return;
  done = true;
  var s = 'long line:';
  while (s.length < 600) s += ' 0123456789';
  mote.log(s + ' END');
}
JS
printf 'version: 2\ntimeout_ms: 1000\nmote_types:\n  - { name: a, firmware: long.js }\nnodes:\n  - { type: a, id: 1 }\n' \
    > "$WORK/long.yaml"
lr=$("$RUNNER" test "$WORK/long.yaml" -v 2>&1 | console | grep 'long line:' | sed 's/.*\] //')
lc=$("$CNGSIM" run "$WORK/long.yaml" 2>&1 | grep 'long line:' | sed 's/.*\] //')
if [ "${#lr}" -eq 608 ] && [ "${lr% END}" != "$lr" ] && [ "$lc" = "$lr" ]; then
    ok "test_runner and cngsim print all 608 bytes of the line"
else
    bad "a 608-byte console line: test_runner ${#lr} bytes, cngsim ${#lc}"
fi
# The shell's history (tail, grep) kept 199 bytes, a JS test script's msg 511.
ls=$(printf 'run 100ms\ntail -n 1\nquit\n' | "$RUNNER" test "$WORK/long.yaml" --shell 2>&1 |
     grep 'long line:' | grep -v '/JS\]' | sed 's/.*\] //')
[ "$ls" = "$lr" ] && ok "the shell's tail shows the whole line" \
    || bad "the shell's tail shows ${#ls} bytes of the line"
cat "$WORK/long.yaml" - > "$WORK/long-js.yaml" <<'YAML'
test:
  js_script_inline: |-
    TIMEOUT(1000);
    while (true) {
      YIELD();
      if (msg.length == 608 && msg.contains(' END')) log.testOK();
    }
YAML
"$RUNNER" test "$WORK/long-js.yaml" -q >/dev/null 2>&1 \
    && ok "a JS test script's msg holds the whole line" || bad "a JS test script's msg holds the whole line"

echo "== ANSI escapes rendered as a terminal leaves the line"
# ESC[0K and ESC[0J erase to the end as ESC[K does (they used to leave the
# rest); ESC[1K from the start, ESC[2K the whole line.  Escapes that are not
# ESC[ drop whole (ESC ( B left its B, an OSC title its text).  cngsim, and
# plain() on test_runner's raw lines, both give what a terminal shows.
cat > "$WORK/esc.js" <<'JS'
var done = false;
function init() { mote.scheduleWakeup(1000000); }
function execute(t_ns) {
  if (done) return;
  done = true;
  var E = String.fromCharCode(27);
  mote.log('k0:abcd' + E + '[3D' + E + '[0Kx');
  mote.log('j0:abcd' + E + '[3D' + E + '[0Jx');
  mote.log('k:abcd' + E + '[3D' + E + '[Kx');
  mote.log('k1:abcd' + E + '[2D' + E + '[1Ky');
  mote.log('k2:abcd' + E + '[2D' + E + '[2Kz');
  mote.log('gone' + E + '[2K');
  var BEL = String.fromCharCode(7);
  mote.log('g:' + E + '(Bab' + E + ')0c' + E + '#8');
  mote.log('h:' + E + '=' + E + '>' + E + '7d' + E + '8e');
  mote.log('o:' + E + ']0;ot-cli-ftd' + BEL + 'f');
  mote.log('s:' + E + ']2;title' + E + '\\g');
  mote.log('a:' + E + ']0;t' + E + '[1mh');
  mote.log('c:i' + E + ']0;cut off');
  mote.log('end');
}
JS
printf 'version: 2\ntimeout_ms: 1000\nmote_types:\n  - { name: a, firmware: esc.js }\nnodes:\n  - { type: a, id: 1 }\n' \
    > "$WORK/esc.yaml"
printf '%s\n' 'k0:ax' 'j0:ax' 'k:ax' '     yd' '     z' 'g:abc' 'h:de' 'o:f' 's:g' 'a:h' 'c:i' 'end' \
    > "$WORK/esc.want"
"$CNGSIM" run "$WORK/esc.yaml" 2>&1 | console | sed 's/^[^]]*\] //' > "$WORK/esc.cngsim"
"$RUNNER" test "$WORK/esc.yaml" -v 2>&1 | console | plain | sed 's/^[^]]*\] //' > "$WORK/esc.runner"
if cmp -s "$WORK/esc.want" "$WORK/esc.cngsim" && cmp -s "$WORK/esc.want" "$WORK/esc.runner"; then
    ok "ESC[K, ESC[0K, ESC[0J, ESC[1K, ESC[2K, ESC ( B, OSC: cngsim and plain() as a terminal"
else
    bad "ANSI erase: cngsim '$(tr '\n' '|' < "$WORK/esc.cngsim")', plain() '$(tr '\n' '|' < "$WORK/esc.runner")'"
fi

echo "== cngsim new -> check -> run"
# A ring of 2 or 3 without a server used to put neighbours out of range.
for spec in "rpl-udp sky 5 grid" "rpl-udp nrf52840-dk 3 line" "rpl-udp nrf52840dk 3 line" "nullnet sky 4 circle" \
            "nullnet sky 2 circle" "nullnet sky 3 circle" "hello cc2538dk 2 random" \
            "hello sky 1 grid" "thread cc2538dk 3 line" "zephyr-echo nrf52840dk 2 line" \
            "zephyr-echo cc1352r1-launchpad 2 grid" "riot-rpl nrf52840dk 5 line"; do
    set -- $spec
    f="$WORK/new/$1-$2-$3-$4.yaml"
    mkdir -p "$WORK/new"
    if ! "$CNGSIM" new "$1" --board "$2" -n "$3" --layout "$4" -o "$f" >/dev/null 2>&1; then
        bad "new $spec"; continue
    fi
    if ! "$CNGSIM" check "$f" >/dev/null 2>&1; then
        bad "check $(basename "$f")"; continue
    fi
    out=$("$CNGSIM" run "$f" -q 2>&1) && ok "new $spec: $out" || bad "new $spec: $out"
done

# A mistyped run target gets a hint: the nearest example, or --board for
# a board name; a name with no near example keeps the plain error.
out=$("$CNGSIM" run zepyr-echo 2>&1); rc=$?
case "$rc:$out" in 2:*"did you mean  cngsim run zephyr-echo"*) ok "run: a misspelt example suggests the right one" ;;
    *) bad "run: misspelt example: exit $rc, '$out'" ;; esac
out=$("$CNGSIM" run riot 2>&1)
case "$out" in *"did you mean  cngsim run riot-rpl"*) ok "run: part of an example's name suggests it" ;;
    *) bad "run: part of a name: '$out'" ;; esac
out=$("$CNGSIM" run nrf52840dk 2>&1)
case "$out" in *"is a board"*"--board nrf52840dk"*) ok "run: a board name points at --board" ;;
    *) bad "run: a board name: '$out'" ;; esac
out=$("$CNGSIM" run qqqqqqqq 2>&1)
case "$out" in *"neither a file nor an example (cngsim examples)"*) ok "run: no near name, no guess" ;;
    *) bad "run: no near name: '$out'" ;; esac
out=$("$CNGSIM" boards --os 2>&1)
case "$out" in *"telosb (untested)"*) ok "boards --os: untested names say so" ;;
    *) bad "boards --os: no '(untested)'" ;; esac

# A check is a substring: riot-rpl's used to wait for "0% packet loss",
# which RIOT's "100% packet loss" contains, so a ping nobody answers passed.
f="$WORK/new/riot-rpl-unanswered.yaml"
"$CNGSIM" new riot-rpl --board nrf52840-dk -n 2 -o "$f" >/dev/null 2>&1
sed -i.bak 's/ping -c 3 -i 500 2001:db8::1/ping -c 3 -i 500 2001:db8::99/' "$f"
out=$("$CNGSIM" run "$f" 2>&1); rc=$?
case "$rc:$out" in
    1:*"100% packet loss"*FAILED*) ok "riot-rpl: a ping nobody answers (100% packet loss) fails the check" ;;
    *) bad "riot-rpl: a ping nobody answers: exit $rc, '$(printf '%s\n' "$out" | tail -1)'" ;;
esac

# thread's check is one network, not one reply: nodes 2 and 3 moved out of
# node 1's range (but not each other's) form a partition of their own, and
# their pings to node 1 go unanswered.  The check used to be the farthest
# node's ping to ff03::1, which node 2 answered, so this passed.
f="$WORK/new/thread-split.yaml"
"$CNGSIM" new thread --board cc2538dk -n 3 --layout line -o "$f" >/dev/null 2>&1
awk '{ print } /^  actions:$/ { print "    - { at_ms: 1000, type: move, node: 2, x: 1030, y: 0 }";
                               print "    - { at_ms: 1000, type: move, node: 3, x: 1060, y: 0 }" }' \
    "$f" > "$WORK/new/thread-split-2.yaml"
out=$("$CNGSIM" run "$WORK/new/thread-split-2.yaml" 2>&1); rc=$?
case "$rc:$out" in
    1:*"100.0%"*"FAILED"*"matched 0/2"*) ok "thread: a network split in two fails the check" ;;
    *) bad "thread: a network split in two: exit $rc, '$(printf '%s\n' "$out" | tail -1)'" ;;
esac
# So does the example's: alone, node 3 leads a partition and is no child.
sed "s#\.\./firmware/#$ROOT/firmware/#" "$ROOT/examples/thread-cc2538.yaml" |
    awk '{ print } /^  actions:$/ { print "    - { at_ms: 400, type: move, node: 3, x: 2000, y: 0 }" }' \
    > "$WORK/new/thread-cc2538-split.yaml"
out=$("$CNGSIM" run "$WORK/new/thread-cc2538-split.yaml" 2>&1); rc=$?
case "$rc:$out" in
    1:*'✗ "child" on node 3'*FAILED*) ok "thread-cc2538: node 3 out of range fails the check" ;;
    *) bad "thread-cc2538: node 3 out of range: exit $rc, '$(printf '%s\n' "$out" | tail -1)'" ;;
esac
# Each node's `thread start` and ping are actions, and a setup holds 64:
# 26 nodes fit (63), 27 are refused (a setup with more actions than that
# used to be written, the loader dropping the rest).
f="$WORK/new/thread-26.yaml"
if "$CNGSIM" new thread -n 26 -o "$f" >/dev/null 2>&1 && "$CNGSIM" check "$f" >/dev/null 2>&1 &&
   [ "$(grep -c 'at_ms: ' "$f")" = 63 ] && grep -q 'node: 26, data: "ping ' "$f"; then
    ok "new thread -n 26: all 63 actions"
else
    bad "new thread -n 26: not all 63 actions"
fi
err=$("$CNGSIM" new thread -n 27 -o "$WORK/new/thread-27.yaml" 2>&1); rc=$?
case "$rc:$err" in 2:*"takes at most 26"*"at most 64"*) ok "new thread -n 27: refused" ;;
    *) bad "new thread -n 27: exit $rc, '$err'" ;; esac

# help new lists each template's boards from templates[] and the bundled
# images: exactly the boards new writes a setup for.  (It spelled some out
# by hand, and they drift.)
"$CNGSIM" help new | awk '/^  [a-z][a-z-]+  / { t = $1; sub(/^  [a-z-]+ +/, "") }
    /^ {15}[^ ]/ && t { sub(/^ +/, "") } /^$/ { t = "" }
    t { line[t] = line[t] " " $0 } END { for (k in line) print k ":" line[k] }' > "$WORK/help-new.txt"
"$CNGSIM" boards | awk 'NR > 1 && NF == 0 { exit } NR > 1 { print $1 }' > "$WORK/board-names.txt"
helpbad=0
for t in $("$CNGSIM" help new | head -1 | sed 's/^cngsim new \[\([^]]*\)\].*/\1/' | tr '|' ' '); do
    listed=$(grep "^$t:" "$WORK/help-new.txt" | sed 's/^[^:]*:[^:]*: *//; s/,//g')
    [ -n "$listed" ] || { bad "help new: no line for $t"; helpbad=1; continue; }
    for b in $(cat "$WORK/board-names.txt"); do
        n=2; [ "$t" = hello ] && n=1
        "$CNGSIM" new "$t" --board "$b" -n "$n" -o "$WORK/new/help-$t-$b.yaml" >/dev/null 2>&1; rc=$?
        case " $listed " in *" $b "*) inhelp=1 ;; *) inhelp=0 ;; esac
        if [ "$rc" = 0 ] && [ "$inhelp" = 0 ]; then bad "help new: $t writes for $b, not listed"; helpbad=1; fi
        if [ "$rc" != 0 ] && [ "$inhelp" = 1 ]; then bad "help new: $t lists $b, which new refuses"; helpbad=1; fi
    done
done
[ "$helpbad" = 0 ] && ok "help new: each template lists exactly the boards new writes for"
grep -q '^rpl-udp:.*up to 16 nodes' "$WORK/help-new.txt" && grep -q '^thread:.*up to 26 nodes' "$WORK/help-new.txt" \
    && grep -q '^zephyr-echo:.*, 2 nodes' "$WORK/help-new.txt" \
    && ok "help new: each template's most nodes, from max_n" || bad "help new: the templates' most nodes"

# riot-rpl's shell commands name the radio's interface, which is the build's
# own: a board with a riot-gnrc-networking image but no interface number is
# refused, not given the nRF52840 DK's 5 (a data directory with a copy of
# that image as the dongle's).
mkdir -p "$WORK/data/firmware/nrf52840-dongle"
ln -s "$ROOT/examples" "$WORK/data/examples"
cp "$ROOT/firmware/nrf52840-dk/riot-gnrc-networking.nrf52840-dk" \
    "$WORK/data/firmware/nrf52840-dongle/riot-gnrc-networking.nrf52840-dongle"
err=$(CNGSIM_DATA="$WORK/data" "$CNGSIM" new riot-rpl --board nrf52840-dongle -n 2 \
      -o "$WORK/new/riot-dongle.yaml" 2>&1); rc=$?
case "$rc:$err" in
    2:*"no setup for nrf52840-dongle"*"interface"*) ok "new riot-rpl on a board without a known interface: refused" ;;
    *) bad "new riot-rpl on a board without a known interface: exit $rc, '$err'" ;;
esac
grep -q '"rpl init 5' "$WORK/new/riot-rpl-unanswered.yaml" \
    && ok "new riot-rpl --board nrf52840-dk: interface 5" || bad "new riot-rpl --board nrf52840-dk: not interface 5"

# Without --board a template takes a board it has images for (sky had none of
# these); --board still overrides it (the loop above).
for spec in "thread cc2538dk" "zephyr-echo nrf52840-dk" "riot-rpl nrf52840-dk" "rpl-udp sky"; do
    set -- $spec
    f="$WORK/new/default-$1.yaml"
    if "$CNGSIM" new "$1" -n 2 -o "$f" >/dev/null 2>&1 && "$CNGSIM" check "$f" >/dev/null 2>&1 &&
       grep -q "firmware/$2/" "$f"; then
        ok "new $1 with no --board takes $2"
    else
        bad "new $1 with no --board takes $2"
    fi
done

# Below 10x the summary has a decimal: a run at half speed said "0x".
out=$("$CNGSIM" run "$ROOT/firmware/sky/hello-world.sky" --duration 1s --speed 0.5 2>&1 | tail -1)
case "$out" in *" (0."[0-9]"x real time)") ok "below 1x: '$out'" ;; *) bad "below 1x: '$out'" ;; esac
out=$("$CNGSIM" run rpl-udp-sky -q 2>&1)
case "$out" in *" ("[1-9][0-9]*[0-9]"x real time)") ok "above 10x, whole: '$out'" ;; *) bad "above 10x: '$out'" ;; esac
# new thread says the network runs slower than real time.
out=$("$CNGSIM" new thread -n 2 -o "$WORK/new/thread-note.yaml" 2>&1)
case "$out" in *"Note: OpenThread's main loop never sleeps"*"idle_skip"*"4.6x"*"0.5x"*) ok "new thread: the speed note" ;;
    *) bad "new thread: no speed note" ;; esac
grep -q '^idle_skip: true ' "$WORK/new/thread-note.yaml" && ok "new thread: the setup turns on idle_skip" \
    || bad "new thread: the setup does not turn on idle_skip"

# A count over any node names no single node: "on any node, the last on node N".
cat > "$WORK/new/count-any.yaml" <<EOF
version: 2
title: a count over any node
timeout_ms: 2000
mote_types:
  - { name: a, firmware: $ROOT/firmware/sky/hello-world.sky }
nodes:
  - { type: a, id: 1 }
  - { type: a, id: 2 }
test:
  steps:
    - { wait: "Hello", count: 2 }
EOF
out=$("$CNGSIM" run "$WORK/new/count-any.yaml" 2>&1)
case "$out" in *'"Hello" ×2 on any node, the last on node '[12]' ('*) ok "a count over any node says so" ;;
    *) bad "a count over any node: '$out'" ;; esac

# Time per hop is a template's own (rpl-udp: 60 s + 20 s a hop): a line of
# 16 is 15 hops deep, so 360 s, and a shorter --duration is warned about.
f="$WORK/new/rpl-udp-hops.yaml"
"$CNGSIM" new rpl-udp -n 16 --layout line -o "$f" >/dev/null 2>&1 && grep -q '^timeout_ms: 360000 ' "$f" \
    && ok "new rpl-udp -n 16 line: 360 s for 15 hops" || bad "new rpl-udp -n 16 line: not 360 s for 15 hops"
err=$("$CNGSIM" new rpl-udp -n 16 --layout line --duration 100s -o "$f" --force 2>&1 >/dev/null)
case "$err" in *"15 hops from node 1; 100 s may be too short"*"about 360 s"*)
    ok "new rpl-udp -n 16 line --duration 100s: warned" ;;
    *) bad "new rpl-udp -n 16 line --duration 100s: '$err'" ;; esac

echo "== cngsim new: layouts that reach node 1, a moved setup, the defaults"
# From 11 nodes up the circle's radius used to exceed the radio range.
for spec in "12 circle" "16 line" "16 random" "16 grid"; do
    set -- $spec
    f="$WORK/new/big-$2.yaml"
    "$CNGSIM" new rpl-udp -n "$1" --layout "$2" -o "$f" >/dev/null 2>&1 \
        && out=$("$CNGSIM" run "$f" -q 2>&1) && ok "new rpl-udp -n $1 $2: $out" \
        || bad "new rpl-udp -n $1 $2: ${out:-not written}"
done
mkdir -p "$WORK/elsewhere"
mv "$WORK/new/big-circle.yaml" "$WORK/elsewhere/"
(cd / && "$CNGSIM" run "$WORK/elsewhere/big-circle.yaml" -q >/dev/null 2>&1) \
    && ok "a setup from new runs after it is moved" || bad "a setup from new runs after it is moved"
# A saved setup keeps the user's own paths relative: to the file it writes,
# however the config was named (./x.yaml used to save absolute paths).
mkdir -p "$WORK/own/fw" "$WORK/own2"
cp "$ROOT/firmware/sky/hello-world.sky" "$WORK/own/fw/"
printf 'version: 2\ntimeout_ms: 1000\nmote_types:\n  - { name: a, firmware: fw/hello-world.sky }\nnodes:\n  - { type: a, id: 1 }\n' \
    > "$WORK/own/x.yaml"
(cd "$WORK/own" && "$CNGSIM" run ./x.yaml --save-config out.yaml -q >/dev/null 2>&1 \
    && "$CNGSIM" run x.yaml --save-config ../own2/out.yaml -q >/dev/null 2>&1)
if grep -q 'firmware: fw/hello-world.sky' "$WORK/own/out.yaml" 2>/dev/null &&
   grep -q 'firmware: ../own/fw/hello-world.sky' "$WORK/own2/out.yaml" 2>/dev/null &&
   (cd / && "$CNGSIM" run "$WORK/own2/out.yaml" -q >/dev/null 2>&1); then
    ok "--save-config writes the setup's own paths relative to the saved file"
else
    bad "--save-config writes the setup's own paths relative to the saved file"
fi
# Enter at every prompt takes the bracketed defaults (the default used to be
# wiped by the answer it shared a buffer with).
python3 - "$CNGSIM" "$WORK/tty" <<'PY' && ok "new on a terminal: Enter takes the defaults" \
    || bad "new on a terminal: Enter takes the defaults"
import os, pty, sys, time
os.makedirs(sys.argv[2], exist_ok=True)
pid, fd = pty.fork()
if pid == 0:
    os.chdir(sys.argv[2])
    os.execv(sys.argv[1], [sys.argv[1], 'new'])
for _ in range(5):
    time.sleep(0.3)
    os.write(fd, b'\n')
try:
    while os.read(fd, 4096):
        pass
except OSError:
    pass
_, st = os.waitpid(pid, 0)
sys.exit(0 if st == 0 and os.path.exists(os.path.join(sys.argv[2], 'sim.yaml')) else 1)
PY
# The node count offered is one the template takes: zephyr-echo's 2 (it
# offered 4, and Enter was refused).
python3 - "$CNGSIM" "$WORK/tty-zephyr" <<'PY' && ok "new on a terminal: zephyr-echo offers 2 nodes and Enter takes them" \
    || bad "new on a terminal: zephyr-echo offers 2 nodes and Enter takes them"
import os, pty, sys, time
os.makedirs(sys.argv[2], exist_ok=True)
pid, fd = pty.fork()
if pid == 0:
    os.chdir(sys.argv[2])
    os.execv(sys.argv[1], [sys.argv[1], 'new'])
out = b''
for answer in [b'zephyr-echo\n'] + [b'\n'] * 4:
    time.sleep(0.3)
    os.write(fd, answer)
try:
    while True:
        b = os.read(fd, 4096)
        if not b:
            break
        out += b
except OSError:
    pass
_, st = os.waitpid(pid, 0)
f = os.path.join(sys.argv[2], 'sim.yaml')
sys.exit(0 if st == 0 and b'Number of nodes [2]' in out and os.path.exists(f) and
         'zephyr-echo-client' in open(f).read() else 1)
PY

echo "== bad input exits 2 and says why"
expect2() {   # label, command...
    label=$1; shift
    err=$("$@" 2>&1 >/dev/null); rc=$?
    if [ "$rc" = 2 ] && [ -n "$err" ]; then ok "$label"; else bad "$label (exit $rc, '$err')"; fi
}
expect2 "unknown command" "$CNGSIM" frobnicate
expect2 "unknown example" "$CNGSIM" run no-such-example
cp "$ROOT/firmware/sky/hello-world.sky" "$WORK/hello.elf"
printf 'version: 2\nmote_types:\n  - { name: a, firmware: hello.elf }\nnodes:\n  - { type: a, id: 1 }\n' \
    > "$WORK/noboard.yaml"
expect2 "an .elf with no board:" "$CNGSIM" run "$WORK/noboard.yaml"
expect2 "test_runner: unknown mode" "$RUNNER" frobnicate
sed 's/name: a,/name: a, board: sky,/' "$WORK/noboard.yaml" > "$WORK/board.yaml"
"$CNGSIM" run "$WORK/board.yaml" --duration 1s -q >/dev/null 2>&1 \
    && ok "the same .elf with board: sky runs" || bad "the same .elf with board: sky runs"
expect2 "an .elf on the command line with no --board" "$CNGSIM" run "$WORK/hello.elf" --duration 1s
"$CNGSIM" run "$WORK/hello.elf" --board sky --duration 1s -q >/dev/null 2>&1 \
    && ok "the .elf with --board sky runs" || bad "the .elf with --board sky runs"
cp "$ROOT/firmware/nrf52840-dongle/hello-world.nrf52840-dongle" "$WORK/hello.nrf52840"
printf 'version: 2\nmote_types:\n  - { name: a, board: nrf52840-dongle, firmware: hello.nrf52840 }\nnodes:\n  - { type: a, id: 1 }\n' \
    > "$WORK/dongle.yaml"
"$CNGSIM" run "$WORK/dongle.yaml" --duration 1s -q >/dev/null 2>&1 \
    && ok "board: nrf52840-dongle on a .nrf52840 image" || bad "board: nrf52840-dongle on a .nrf52840 image"
expect2 "a duration without a unit" "$CNGSIM" run hello-sky -t 10
expect2 "a duration longer than a run can simulate (720h)" "$CNGSIM" run hello-sky --duration 720h
expect2 "a duration under 1 ms" "$CNGSIM" run hello-sky --duration 0.0004s
expect2 "test_runner -t beyond an int" "$RUNNER" multinode "$ROOT/firmware/sky/hello-world.sky" -t 3000000000
expect2 "test_runner -t that is no number" "$RUNNER" multinode "$ROOT/firmware/sky/hello-world.sky" -t 12x
expect2 "rpl-udp with more nodes than the server answers" "$CNGSIM" new rpl-udp -n 17 -o "$WORK/x.yaml"
expect2 "nullnet with one node (nothing to receive from)" "$CNGSIM" new nullnet -n 1 -o "$WORK/x.yaml"
expect2 "zephyr-echo with three nodes (the samples' addresses are fixed)" "$CNGSIM" new zephyr-echo --board nrf52840-dk -n 3 -o "$WORK/x.yaml"
expect2 "thread on a board without an OpenThread image" "$CNGSIM" new thread --board sky -n 2 -o "$WORK/x.yaml"
sed -e 's/node: 2 }/node: 77 }/' -e "s#\.\./firmware/#$ROOT/firmware/#g" \
    "$ROOT/examples/grid-sky.yaml" > "$WORK/n77.yaml"
expect2 "check: a step names a node the setup does not have" "$CNGSIM" check "$WORK/n77.yaml"
printf '{ "nodes": [ { "firmware": "%s" }, { "firmware": "%s/missing.sky" } ],\n  "mote_types": [ { "firmware": "%s" } ] }\n' \
    "$ROOT/firmware/sky/hello-world.sky" "$WORK" "$ROOT/firmware/sky/hello-world.sky" > "$WORK/v1.json"
expect2 "check: a v1 setup with mote_types and a missing image" "$CNGSIM" check "$WORK/v1.json"

echo "== check: radio reachability (advisory)"
# check warns when the nodes form groups with no radio path between them,
# from the medium's own range test (inclusive: a node exactly at tx_range
# is in range), and never changes the exit code: a split can be intended.
reach() {   # what, expected (warn|quiet), file
    out=$("$CNGSIM" check "$3" 2>&1); rc=$?
    case "$2:$rc:$out" in
        warn:0:*"warning: "*"radio"*) ok "check: $1" ;;
        quiet:0:*"warning: "*) bad "check: $1 (warned: '$out')" ;;
        quiet:0:*) ok "check: $1" ;;
        *) bad "check: $1 (exit $rc, '$out')" ;;
    esac
}
pair() {    # file, medium line, x of node 2, positions? (yes|no)
    { printf 'version: 2\n%s\nmote_types:\n  - { name: a, firmware: "%s" }\nnodes:\n' \
          "$2" "$ROOT/firmware/sky/hello-world.sky"
      if [ "$4" = yes ]; then
          printf '  - { type: a, id: 1, x: 0, y: 0 }\n  - { type: a, id: 2, x: %s, y: 0 }\n' "$3"
      else
          printf '  - { type: a, id: 1, x: 0, y: 0 }\n  - { type: a, id: 2 }\n'
      fi; } > "$1"
}
pair "$WORK/r-at.yaml"   "medium: { type: udgm, tx_range: 30 }" 30 yes
pair "$WORK/r-out.yaml"  "medium: { type: udgm, tx_range: 30 }" 30.001 yes
pair "$WORK/r-nopos.yaml" "medium: { type: udgm, tx_range: 30 }" 0 no
pair "$WORK/r-none.yaml" "medium: { type: none }" 500 yes
pair "$WORK/r-plug.yaml" "medium: { type: lossy, tx_range: 30 }" 500 yes
reach "a pair exactly at tx_range is in range" quiet "$WORK/r-at.yaml"
reach "a pair just beyond tx_range is warned about" warn "$WORK/r-out.yaml"
reach "a node the runner places itself: no verdict" quiet "$WORK/r-nopos.yaml"
reach "medium none: no verdict" quiet "$WORK/r-none.yaml"
reach "a plugin medium: no verdict" quiet "$WORK/r-plug.yaml"
reach "a connected example" quiet grid-sky
out=$("$CNGSIM" check energy-ladder-nrf52840 2>&1); rc=$?
case "$rc:$out" in
    0:*"6 nodes form 3 groups"*"nodes 1, 2"*"nodes 3, 4"*"nodes 5, 6"*) ok "check: an intended split is listed, exit 0" ;;
    *) bad "check: energy-ladder split (exit $rc, '$out')" ;;
esac
"$CNGSIM" new rpl-udp --board sky -n 9 --layout grid -o "$WORK/r-grid.yaml" >/dev/null 2>&1
sed 's/tx_range: [0-9.]*/tx_range: 1/' "$WORK/r-grid.yaml" > "$WORK/r-grid1.yaml"
reach "a generated grid" quiet "$WORK/r-grid.yaml"
out=$("$CNGSIM" check "$WORK/r-grid1.yaml" 2>&1); rc=$?
case "$rc:$out" in
    0:*"no node is in radio range of any other"*"nodes 1-9"*) ok "check: tx_range 1 m on that grid: every node alone, exit 0" ;;
    *) bad "check: tx_range 1 m grid (exit $rc, '$out')" ;;
esac

echo "== board names from Zephyr (west build -b), RIOT (BOARD=) and older Zephyr"
# Each name a system gives a board, as  board:  on a mote type, loads as
# that board; a near miss is refused with the names it may have meant.
cp "$ROOT/firmware/nrf52840-dk/zephyr-hello-world.nrf52840-dk" "$WORK/zephyr.elf"
for pair in nrf52840dk/nrf52840=nrf52840-dk nrf52840dk=nrf52840-dk \
            nrf52840dk_nrf52840=nrf52840-dk nrf52840dongle/nrf52840=nrf52840-dongle \
            nrf52840dongle=nrf52840-dongle nrf54l15dk/nrf54l15/cpuapp=nrf54l15-dk \
            nrf54l15dk=nrf54l15-dk xiao_nrf54l15/nrf54l15/cpuapp=nrf54l15-xiao \
            cc1352r1_launchxl=cc1352r1-launchpad cc1352r1_launchxl/cc1352r=cc1352r1-launchpad \
            cc1352-launchpad=cc1352r1-launchpad cc1312r7_lp=cc1312r7-launchpad \
            cc1312r7_lp/cc1352r7=cc1312r7-launchpad firefly=zoul-firefly telosb=sky \
            z1=z1 cc2538dk=cc2538dk; do
    name=${pair%=*} want=${pair#*=}
    printf 'version: 2\nmote_types:\n  - { name: a, board: "%s", firmware: zephyr.elf }\nnodes:\n  - { type: a, id: 1 }\n' \
        "$name" > "$WORK/alias.yaml"
    got=$("$CNGSIM" check "$WORK/alias.yaml" 2>&1 | tail -1 | awk '{ print $2 }')
    [ "$got" = "$want" ] && ok "board: $name is $want" || bad "board: $name is $want (got '$got')"
done
"$CNGSIM" run "$WORK/zephyr.elf" --board nrf52840dk/nrf52840 --duration 1s -q >/dev/null 2>&1 \
    && ok "a west build's zephyr.elf with --board nrf52840dk/nrf52840 runs" \
    || bad "a west build's zephyr.elf with --board nrf52840dk/nrf52840 runs"
for near in "nrf52840:nrf52840-dongle, nrf52840-dk" "nRF52840-DK:nrf52840-dk" "skyy:sky" \
            "cc1312-launchpad:cc1352r1-launchpad, cc1312r7-launchpad"; do
    name=${near%%:*} want=${near#*:}
    err=$("$CNGSIM" run "$WORK/zephyr.elf" --board "$name" --duration 1s 2>&1 >/dev/null); rc=$?
    case "$rc:$err" in
        "2:"*"did you mean $want?"*) ok "--board $name: exit 2, did you mean $want?" ;;
        *) bad "--board $name: exit $rc, '$err'" ;;
    esac
done
expect2 "--board with nothing close" "$CNGSIM" run "$WORK/zephyr.elf" --board xyz --duration 1s
err=$("$RUNNER" mixed-multinode "$WORK/zephyr.elf" --board nrf52840 -t 1000 2>&1 >/dev/null); rc=$?
case "$rc:$err" in 2:*"did you mean"*) ok "test_runner --board nrf52840: exit 2 with the names" ;;
    *) bad "test_runner --board nrf52840: exit $rc, '$err'" ;; esac
# Without --board: a west build's .config names the board, as does RIOT's
# bin/<BOARD>/ directory; a target that is not a board here is refused.
mkdir -p "$WORK/west/build/zephyr" "$WORK/riot/bin/nrf52840dk"
cp "$WORK/zephyr.elf" "$WORK/west/build/zephyr/zephyr.elf"
printf 'CONFIG_BOARD="nrf52840dk"\nCONFIG_BOARD_TARGET="nrf52840dk/nrf52840"\n' \
    > "$WORK/west/build/zephyr/.config"
out=$("$CNGSIM" run "$WORK/west/build/zephyr/zephyr.elf" --duration 1s 2>&1); rc=$?
case "$rc:$out" in 0:*"runs as nrf52840-dk"*"Hello World!"*) ok "zephyr.elf: the board from build/zephyr/.config" ;;
    *) bad "zephyr.elf: the board from build/zephyr/.config: exit $rc" ;; esac
# That board is the image's own: next to an image named <app>.<board> it
# used to become a global --board, and hello-world.sky was refused ("the
# file name says sky").  test_runner takes the same as --board FILE=NAME.
out=$("$CNGSIM" run "$ROOT/firmware/sky/hello-world.sky" "$WORK/west/build/zephyr/zephyr.elf" \
      --duration 1s 2>&1); rc=$?
if [ "$rc" = 0 ] && printf '%s\n' "$out" | grep -qF '[Node 1/sky] Hello, world' &&
   printf '%s\n' "$out" | grep -qF '[Node 2/nrf52840-dk Zephyr] Hello World!'; then
    ok "hello-world.sky and a west build's zephyr.elf: each on its own board"
else
    bad "hello-world.sky and a west build's zephyr.elf: exit $rc, '$(printf '%s\n' "$out" | tail -1)'"
fi
out=$("$RUNNER" test "$ROOT/firmware/sky/hello-world.sky" "$WORK/zephyr.elf" \
      --board "$WORK/zephyr.elf=nrf52840dk/nrf52840" -t 1000 2>&1); rc=$?
case "$rc:$out" in
    0:*"Hello World! nrf52840dk/nrf52840"*) ok "test_runner --board FILE=NAME: that image's board alone" ;;
    *) bad "test_runner --board FILE=NAME: exit $rc" ;;
esac
printf 'CONFIG_BOARD="nrf52840dk"\nCONFIG_BOARD_TARGET="nrf52840dk/nrf52811"\n' \
    > "$WORK/west/build/zephyr/.config"
expect2 "zephyr.elf whose .config names nrf52840dk/nrf52811" \
    "$CNGSIM" run "$WORK/west/build/zephyr/zephyr.elf" --duration 1s
cp "$ROOT/firmware/nrf52840-dk/riot-gnrc-networking.nrf52840-dk" "$WORK/riot/bin/nrf52840dk/gnrc_networking.elf"
out=$("$CNGSIM" run "$WORK/riot/bin/nrf52840dk/gnrc_networking.elf" --duration 1s 2>&1); rc=$?
case "$rc:$out" in 0:*"runs as nrf52840-dk"*"This is RIOT"*) ok "RIOT bin/nrf52840dk/*.elf: the board from its directory" ;;
    *) bad "RIOT bin/nrf52840dk/*.elf: the board from its directory: exit $rc" ;; esac
# Only a RIOT board name makes bin/<dir>/ a RIOT build: bin/foo/app.elf gets
# the usual .elf error (it was "the RIOT build directory names board 'foo'").
mkdir -p "$WORK/notriot/bin/foo"
cp "$ROOT/firmware/sky/hello-world.sky" "$WORK/notriot/bin/foo/app.elf"
err=$("$CNGSIM" run "$WORK/notriot/bin/foo/app.elf" --duration 1s 2>&1); rc=$?
case "$rc:$err" in
    2:*RIOT*) bad "bin/foo/app.elf: taken for a RIOT build: '$err'" ;;
    2:*"unknown extension '.elf'"*) ok "bin/foo/app.elf: not a RIOT build, the usual .elf error" ;;
    *) bad "bin/foo/app.elf: exit $rc, '$err'" ;;
esac
"$CNGSIM" boards --os > "$WORK/boards-os.out" 2>&1 && grep -q '^nrf52840-dk  *nrf52840dk/nrf52840  *nrf52840dk  *ot-nrf528xx' "$WORK/boards-os.out" \
    && ok "boards --os: the nRF52840 DK's Zephyr, RIOT and OpenThread names" \
    || bad "boards --os: the nRF52840 DK's Zephyr, RIOT and OpenThread names"
# The alias list wraps three to a row, each row but the last ending in a
# comma (the comma was missing where a row wrapped).
awk '/take any of these names/ { t = 1; next } t && /^  / { print; if (/\.$/) exit }' \
    "$WORK/boards-os.out" > "$WORK/aliases.out"
if [ "$(wc -l < "$WORK/aliases.out")" -gt 1 ] &&
   [ "$(sed '$d' "$WORK/aliases.out" | grep -vc ',$')" = 0 ] && tail -1 "$WORK/aliases.out" | grep -q '\.$'; then
    ok "boards --os: a comma where the alias list wraps"
else
    bad "boards --os: the alias list's rows: $(tr '\n' '|' < "$WORK/aliases.out")"
fi

echo "== Ctrl-C is an interruption, not a failed check"
"$CNGSIM" run rpl-udp-sky --duration 3000s --speed 1 > "$WORK/int.out" 2>&1 &
pid=$!
sleep 3
kill -INT "$pid"
wait "$pid"; rc=$?
if [ "$rc" = 130 ] && grep -q '^INTERRUPTED' "$WORK/int.out"; then
    ok "exit 130: $(tail -1 "$WORK/int.out")"
else
    bad "Ctrl-C: exit $rc, '$(tail -1 "$WORK/int.out")'"
fi
# -v shows the simulator's own output unfiltered; it still says INTERRUPTED.
"$CNGSIM" run rpl-udp-sky -v --duration 3000s --speed 1 > "$WORK/intv.out" 2>&1 &
pid=$!
sleep 3
kill -INT "$pid"
wait "$pid"; rc=$?
if [ "$rc" = 130 ] && grep -q '^INTERRUPTED' "$WORK/intv.out"; then
    ok "-v: exit 130: $(grep '^INTERRUPTED' "$WORK/intv.out")"
else
    bad "-v Ctrl-C: exit $rc, '$(tail -1 "$WORK/intv.out")'"
fi

echo "== Simulated time stopped at one instant: a stall, not a failed check"
CSIM_SPIN_LIMIT=1 "$CNGSIM" run rpl-udp-sky --duration 30s > "$WORK/stall1.out" 2>&1; rc=$?
CSIM_SPIN_LIMIT=1 "$CNGSIM" run rpl-udp-sky --duration 30s > "$WORK/stall2.out" 2>&1
if [ "$rc" = 5 ] && grep -q '^STALLED' "$WORK/stall1.out" &&
   grep -q '^Run ended: simulated time stopped at .*: node [0-9]* kept it there' "$WORK/stall1.out"; then
    ok "exit 5: $(grep '^Run ended' "$WORK/stall1.out")"
else
    bad "stall: exit $rc, '$(tail -1 "$WORK/stall1.out")'"
fi
if [ "$(grep '^Run ended' "$WORK/stall1.out")" = "$(grep '^Run ended' "$WORK/stall2.out")" ]; then
    ok "the same stall point on a second run"
else
    bad "stall point differs: $(grep '^Run ended' "$WORK/stall2.out")"
fi
CSIM_SPIN_LIMIT=1 "$RUNNER" test "$ROOT/examples/rpl-udp-sky.yaml" -q \
    --ui-record "$WORK/stall.json" > "$WORK/stall3.out" 2>&1; rc=$?
if [ "$rc" = 5 ]; then ok "test_runner: exit 5"; else bad "test_runner stall: exit $rc"; fi
# The stall is an observer event (SIM_OBS_SIM_STALLED): the timeline puts it
# on the named node's row at the instant time stopped, so a recording shows it.
if python3 - "$WORK/stall.json" "$WORK/stall3.out" <<'PY'
import json, re, sys
doc = json.load(open(sys.argv[1]))
m = re.search(r'^Run ended: simulated time stopped at ([0-9.]+) s: node (\d+)',
              open(sys.argv[2]).read(), re.M)
t_us, node = int(m.group(1).replace(".", "")) // 1000, int(m.group(2))
hits = [e for d in doc["deltas"] for e in d.get("6", [])
        if e[2] == 8 and str(e[4]).startswith("simulated time stopped")]
sys.exit(not (len(hits) == 1 and hits[0][0] == t_us and hits[0][1] == node))
PY
then ok "--ui-record: the stall is on the node's timeline row"
else bad "--ui-record: no stall entry for the node named"; fi

echo "== README platform table vs cngsim boards"
"$CNGSIM" boards > "$WORK/boards.out" 2>&1
awk '/^## Supported platforms/ { t = 1; next } /^## / { t = 0 } t && /^\| `\./' "$ROOT/README.md" \
    > "$WORK/readme-rows.txt"
# Each extension a row names must load, as the board `check` reports for it;
# together they must cover every board in the registry.
: > "$WORK/covered.txt"
for ext in $(grep -oE '`\.[a-z0-9-]+`' "$WORK/readme-rows.txt" | tr -d '`.' | sort -u); do
    : > "$WORK/image.$ext"
    printf '{ "version": 2, "mote_types": [ { "name": "t", "firmware": "%s" } ], "nodes": [ { "type": "t" } ] }\n' \
        "$WORK/image.$ext" > "$WORK/ext.json"
    if "$CNGSIM" check "$WORK/ext.json" > "$WORK/ext.out" 2>&1; then
        board=$(tail -1 "$WORK/ext.out" | awk '{ print $2 }')
        echo "$board" >> "$WORK/covered.txt"
        ok "README .$ext loads as $board"
    else
        bad "README .$ext: $(head -1 "$WORK/ext.out")"
    fi
done
for b in $(awk 'NR > 1 && NF == 0 { exit } NR > 1 { print $1 }' "$WORK/boards.out"); do
    grep -qxF "$b" "$WORK/covered.txt" || bad "board $b (cngsim boards) has no README row"
done

echo
if [ "$fails" -eq 0 ]; then echo "check-cngsim: OK"; else echo "check-cngsim: $fails failed"; fi
[ "$fails" -eq 0 ]
