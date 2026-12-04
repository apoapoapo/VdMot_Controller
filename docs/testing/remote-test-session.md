# Testing on the real hardware from a Claude Code session

This guide is for a Claude Code session (or a person) that tests the v2
firmware on installed hardware through the web API of the ESP32. It
describes the setup, the rules, the API calls used for tests and the
standard test procedures.

## Setup

- The boards are only reachable from the maintainer's local network. A
  cloud session reaches them through a folder on the maintainer's computer
  that is shared with Remote Control (Claude desktop app: Settings → Claude
  Code → Remote Control). The session lists it with `list_computer_folders`
  and attaches it with `request_computer_folder`; commands (e.g. `curl`)
  then run on that computer.
- The shared folder holds a file `vdmot.env` with the addresses and the
  web login, e.g.:

  ```sh
  VDMOT_BOARDS="eg=192.168.1.50 dg=192.168.1.51"
  VDMOT_USER=admin
  VDMOT_PWD=...
  ```

  Credentials are never pasted into the chat and never printed: read them
  with `source vdmot.env` (or a `.netrc` file and `curl --netrc-file`) and
  do not echo them. Without a web user configured, no login is needed.
- Firmware: branch `claude/brave-brown-fzaxm7`. The version installed on a
  board is in `/api/health` and `/api/state`. Flashing is done by the
  maintainer unless they ask otherwise.

## Rules

- The heating is in use. Test one valve at a time, end every valve test,
  and leave valves at their normal position when done.
- No calibration of all valves, no configuration changes, no firmware
  updates and no STM32 resets without asking first.
- A reference run takes up to about 15 s, a calibration about 2 minutes
  per valve; wait for a job to finish before starting the next one
  (`/api/state`, the valve mode is not moving).
- Channels in the API are 0-based (`ch=0` is valve 1 in the web page).

## API calls used for tests

All requests: `curl -s -u "$VDMOT_USER:$VDMOT_PWD" http://<board>/...`.
POST parameters are form fields (`-d ch=3 -d endstop=close`). Responses of
commands are `{"ok":true}` or `{"ok":false,"error":"..."}`; `ok` only means
the command was queued.

| Call | Purpose |
|---|---|
| `GET /api/health` | firmware versions, link and STM32 status |
| `GET /api/state` | valves (mode, position, target, flags), zones, sensors, `move_seq` (changes after every motor run) |
| `GET /api/log` | log entries of both controllers (calibration results, reference drift, faults) |
| `GET /api/moves?ch=N` | reports of the last motor runs (all channels without `ch`): job, direction, from/to, pulses, coast pulses, expected pulses, interval statistics, load profile |
| `POST /api/valvetest` `action=start&ch=N` | starts the valve test: the valve is no longer controlled |
| `POST /api/valvetest` `action=goto&pos=P` | moves the valve under test to `P` % of the stroke |
| `POST /api/valvetest` `action=step&delta=D` | moves by `D` in 0.1 % (−1000…1000) |
| `POST /api/valvetest` `action=end` | ends the test; the valve returns to its normal position |
| `POST /api/reference` `ch=N&endstop=close\|open` | reference run into the endstop (beyond 0 % / 100 %); logs the drift, then returns to the target |
| `POST /api/calibrate` `ch=N` | calibration of one valve (ask first) |
| `POST /api/stop` `ch=N` | stops a running job |
| `POST /api/capture` `ch=N` | records the next job of valve N (every edge and the current); `ch=off` cancels |
| `GET /api/capture.csv` | the recorded job, once the capture state is `done` (`capture.state` in `/api/state`) |
| `GET /api/config` | configuration (read only for tests) |

## Test procedures

### Drift of the position tracking

The reference run compares the counted pulses with the pulses the STM32
expected from its tracked position. The log line reads e.g.
`valve 3 at the closing endstop: 2210 pulses, expected 2460, drift -250`;
the run also shows up in `/api/moves` (job `reference`, `target_pulses` =
expected). Negative drift towards the closing endstop means the valve was
more closed than tracked.

1. `action=start&ch=N`, `action=goto&pos=50`, wait for the move.
2. `/api/reference ch=N endstop=close` once to start from a known position.
3. Run the pattern under test, e.g. 30 × (`step delta=10`, `step
   delta=-10`), or open/close in the range where the flow changes; wait for
   every move (`move_seq` changes) before sending the next one.
4. `/api/reference ch=N endstop=close` and read the drift from `/api/log`.
5. Optionally the same with `endstop=open`.
6. `action=end`.

Drift of a few pulses per hundred moves is expected; the stroke is about
3000–4000 pulses, 1 % is about 30–40 pulses.

### Recording a job for the pulse analysis

1. `POST /api/capture ch=N`, then start the job (a valve-test move, a
   reference run or, if agreed, a calibration).
2. Poll `/api/state` until the capture is `done` (the ESP32 then fetches
   the data from the STM32, a few seconds).
3. `GET /api/capture.csv > capture.csv`. The CSV has three sections:
   `runs` (job, direction, end, from/to of every run of the job), `edges`
   (`run,index,t_us,iv_us,class,resync`; class e.g. counted, ignored,
   merged) and the motor current samples; see
   `docs/protocol/stm32-esp32-link.md` (`CAPTURE`, `GET_CAPTURE`) for the
   details.

### Flow tests (ground floor only)

The ground floor manifold has flow meters. With the valve test, step
through the stroke and note at which position the flow starts and where it
stops changing; these are the "Flow from %" / "Flow to %" values in the
valve settings. A reference run to the closing endstop before and after
the series shows whether the positions were still right.

## Open questions

- Is the drift after many small moves now small enough (start blanking at
  17 ms and split merging)?
- Are the first edges in the closing direction at 19–35 ms after switching
  on always real pulses? (At most about one pulse per move.)
- Does the 0 % point (force rise before the closing endstop) stay
  repeatable over several calibrations of the same valve?
