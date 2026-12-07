# tinyseptena: agent notes

## Which board

Waveshare ESP32-S3-Touch-AMOLED-1.75 round only (`amoled-175-round`).
`pin_config.h`, `board_display.*` and `board_input.*` are copied unchanged
from tinyarcana (61a031f); `text.*` started there and has changed since; `provision.*` and the Wi-Fi loop from
tinytram (a1471c4). Do not change a pin without a source.

Read the MAC before every flash. The desk has several identical boards with
different pin maps; `AGENTS.local.md` (not in the repo) names the unit this
firmware belongs on. If the MAC on the cable is not that one, stop.

```sh
~/.platformio/penv/bin/python ~/.platformio/packages/tool-esptoolpy/esptool.py -p /dev/cu.usbmodem101 read-mac
```

## Serial port

The Headroom LaunchAgent can own `/dev/cu.usbmodem*`. `lsof` tells you who
has it; see tinyarcana's `AGENTS.local.md` for how to stop and restart it.
`read-flash` at 460800 or 921600 baud fails on this unit with "Serial data
stream stopped"; read at 115200. Uploads at 460800 work.

## Build

`pio run -t upload` on the laptop, under `build-lock`. Flash needs the board
on the laptop's USB, so this does not go to mz-mini.

## Backend contract

The orb is a reference client of Septena's open Companion Snapshot API
(`GET /v1/companion/snapshot`, septena CD5 `#979`), paired with the live
revision socket (`/v1/tasks/live`) and deliberate-gesture verb routes in
`backend/src/api/tasksRest.ts`. Sign-in is the device code flow
(`/v1/auth/device/start` + `/poll`, ADR 0016): refresh token in NVS namespace
`septena`, access token in RAM. A refresh is a rotation: the new refresh token
is written before anything else. 401 `invalid_grant` on refresh means signed out, and the orb
shows a new code. The server host defaults to `SEPTENA_HOST` and can be
overridden via NVS `septena.host`.

Task rules stay strictly on the server. Zero local thresholds live in
`face.cpp`: `dueState`, `stuck`, `working`, `workedOnToday`, `waitingOn`,
`doing`, `account.posixTz`, `dailyReviewTime`, and typed witness `events` all
come from the snapshot.

## Before you build

Read `docs/PRODUCT.md` (principles) and `docs/ROADMAP.md` (order, arrival
rules, the audio pin warning).

## Generated files

`src/fonts/*.h` and `src/root_ca.h` come from `scripts/build_assets.py`
(Pillow; tinyarcana's `.venv` has it). The root store is the macOS system
keychain, so nothing is downloaded. Cloudflare can serve api.septena.app from
Google Trust Services or Let's Encrypt: keep both families in `ROOTS`.

`src/motion.h` comes from `scripts/build_assets.py motion` (no Pillow). It
reads the app's motion tokens, `../septena/registry/tokens.json` (or
`$SEPTENA_REGISTRY`). The completion stamp, the settle time and the
day-cleared burst are the app's (septena `docs/DesignSpec.md` §9, "One
completion motion, every surface"). Never type a motion number in `face.cpp`:
change the app's tokens and rerun the script.

## Row anatomy

A Today tile is the orb's task row. It draws the checkbox from the app's
`registry/surfaces.json` `taskRow.box` (septena ADR 0068 §5) and nothing
else: no pulse, ring or mark the app does not draw. Tag each draw site in
`face.cpp` with `row-mark: <id>`. `scripts/check-row-anatomy.sh` runs the
app's `scripts/lint-row-anatomy.mjs` against `face.cpp`; run it before a
flash.
