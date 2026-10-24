# Agent evidence: run directories and capabilities

Cooja-NG's side of the [agent-sim protocol](https://github.com/joakimeriksson/agent-sim-protocol)
(strawman `agent-sim/0.3`). The protocol is the contract; this note says what this tree
implements of it, where, and what implementing it turned up. Milestone M1 is the batch side:
a run leaves evidence that a coding agent or a CI job can read without parsing console output.

## What a run leaves behind

    ./build/test_runner test configs/chain-4node-sky.yaml --run-dir out/chain
    ./build/test_runner capabilities --json

`--run-dir DIR` claims a directory before anything else happens, so every way a run can end,
a mistyped flag included, ends in a `result.json`. A directory that already holds a
`result.json` is refused (exit 2) unless `--overwrite` is given, which removes the previous
run's artifacts first.

| file | written | content |
| --- | --- | --- |
| `config.effective.yaml` | at start | the configuration that ran: a loadable config |
| `events.ndjson` | during the run | the observer stream, one JSON object per line |
| `scenario.replay.yaml` | at the end | the effective configuration, scheduled actions stripped, plus every action with `action_seq`, `t` and `applied` |
| `capabilities.json` | at the end | what the build that produced the run advertises |
| `result.json` | last, via rename | verdict, termination reason, exit code, seed, firmware hashes, conditions |

A run that never started (unknown option, a config that does not load, an unknown medium or
plugin) leaves `result.json` only, with `termination_reason: configuration_error`, exit 2 and a
`message`. An unknown medium, plugin or built-in service used to be a warning followed by a run
on the defaults; it is now a configuration error, because the result of such a run answers a
question nobody asked.

Every event carries `type`, `t` (integer nanoseconds), `node` (the Cooja node id, never the
slot index) and a strictly increasing `seq`. The types written today are `log`, `tx`, `radio`,
`led`, `interference`, `mote_added`, `mote_removed` and `action`; `capabilities` advertises
exactly this list. Conditions in `result.json` are the JSON test vocabulary in the protocol's
spelling: steps and validators are `expect log_contains`, `fail_on` patterns are
`invariant no_event` over log lines. A decided condition names the `t` and the `seq` of the
event that decided it.

Exit codes are the shell's table (`docs/shell.md`), which is the protocol's:
0 completed/pass, 1 assertion_failed, 2 configuration_error, 5 guest_failure, 6 timeout_wall,
7 cancelled, anything else 4 simulator_error.

## Where it lives

- `src/services/json_export_service.c`: a `sim_service_ops_t` like pcap. It only reads the
  observer stream. It is attached before the json-test service, so a condition satisfied by a
  line can read the `seq` that line was just given.
- `src/services/run_dir.c`: the directory, `scenario.replay.yaml`, `result.json` and the total
  mapping from exit code to termination reason and verdict.
- `src/services/capabilities.c`: targets, media and services from the registries; nothing is
  advertised that the batch runner does not implement, so `operations` is `["capabilities"]`
  until sessions exist.
- `src/sim/sim_control.c`: an optional action recorder. JSON test actions, the JS executor,
  the shell and the UI all mutate the simulation through `sim_control`, so one hook records
  every one of them, refused ones included (`applied: false`).
- `src/common/sha256.c`: firmware is named by content.
- `test/test_mixed_multinode.c`: `run_mixed_multinode_test` is now a wrapper that claims the
  run directory, runs, and finishes it.

Without `--run-dir` none of this is active. `tools/check-baseline.sh` reports all nine
workloads byte-identical to the parent revision, and the console output of a run is the same
with and without `--run-dir` apart from the wall-clock lines.

`tools/check-agent-evidence.sh` records the four run kinds (pass, assertion failure,
configuration error, wall timeout with a pending action), asserts their exit codes, the
refusal of a finished directory and a byte-identical `events.ndjson` across two runs, and runs
the protocol's conformance checker on each when `AGENT_SIM_PROTOCOL` points at the repository.

## What implementing it turned up

1. **Radio observer events carried no frame.** `SIM_OBS_RADIO_TX_*` were emitted with a kind, a
   time and a mote, only while the UI was up; nothing filled or read `u.radio`. A `tx` event
   needs channel and length, so the runner now emits the completed frame (channel, MAC bytes)
   when an exporter is attached.
2. **A frame is known when it ends.** `tx` is therefore stamped with the end of the frame and
   carries `start`. Stamping it with the start put it behind events already written for the
   node (up to a frame, 7.6 ms) and broke the protocol's rule that `t` does not go backwards
   per node.
3. **There is no `rx` yet.** The observer's receive path has no sender; that is the one
   observer change the protocol plan lists for the next step.
4. **`t` still goes backwards on ARM motes.** Sky and nRF54L15 runs are in order. On CC2538 and
   nRF52840 three clocks disagree: console lines are stamped from `cpu.sim_time_ns`, radio state
   from the cycle counter, and frames from the radio bus. A line printed before a
   transmission can carry a stamp several milliseconds after it (worst seen 6.8 ms), and on
   CC2538 the state machine leaves TX about 350 µs before the bus's end of frame. The exporter
   does not alter stamps; it counts the regressions and `result.json` reports them as
   `event_time_regressions`. The stamps are observation only (the PCAP timing and the
   simulation are unaffected), but they are wrong by up to a clock tick and worth fixing in
   the motes.
5. **Radio and LED state of MSP430 motes is sampled** once per scheduler slice, so those events
   carry the slice time. `capabilities.limitations.notes` says so.
6. **`send_all` has no node**, while the protocol requires `node` on every event. Its `action`
   event is written without one.
7. **An action that was never applied has no event.** The checker's rule D4 compared all replay
   actions with the `action` events; it has to compare the applied ones.

## Not in M1

Loading `scenario.replay.yaml` back through `test`, sessions (`run_until`, `action`,
`observe`), `rx` events, metrics, and the JS test engine's conditions in `result.json`.

## M4 — state timing

The research primitive is the state timeline: every radio and CPU state transition with an
exact stamp, and time in each state per node.  The streams themselves — the chip models' state
callbacks (CC2420, CC2538, nRF52840, nRF54L15), the cores' power-mode transitions with the LPM
level, the per-core clocks and the monotone per-node stamps, the component lanes, the air-time
events — landed on main with the energest plugin's exact time in state (#103, #102, #106;
design and validation in `docs/energest.md`, the agreement against the firmware's own Energest
in `tools/check-energest-agreement.py` and `tools/check-energest.sh`).  They are on while
power-state tracking is on (`sim_runtime_set_power_states`), which a run directory turns on.

What the run directory adds on top of those streams:

- **Time in state in `result.json`**: the events exporter sums every radio and CPU transition
  it sees per node (a node starts with its radio off and its core executing at `mote_added`)
  into `radio_time_in_state`, `radio_duty_cycle` and `cpu_time_in_state`, each with its
  definition, the cores' own `lpm_ns` totals (`SIM_OBS_CPU_STATE`) as the cross-check.  The
  sums use the same stamps the energest plugin's CSV does, so the two agree by construction.
- **`cpu` events** in `events.ndjson` with `--cpu-events` (`active`, `lpm0`..`lpm4`, `sleep`,
  `pm1`..`pm3`): roughly a thousand lines per node-second on a Contiki tick, which is why they
  are opt-in; the sums are kept either way.
- **Ordering**: stamps are written as they are and a step backwards within a node is declared
  in `event_time_regressions`, which the protocol's E1 rule allows exactly that many of (an ARM
  overrun wound back at its slice horizon, issue #76, steps the node's clock back; a cc2538
  frame's bus `tx` end is after the chip's own TX→RX change).  Raising such stamps to the
  node's previous one was tried and withdrawn: it moved cpu and radio changes by milliseconds
  onto late log stamps.  The time-in-state sums use the unraised stamps.
- `capabilities --json` lists the `cpu` observation and the three metrics.
