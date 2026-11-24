# tinyseptena: agent notes

## Which board

Waveshare ESP32-S3-Touch-AMOLED-1.75 round only (`amoled-175-round`).
`pin_config.h`, `board_display.*`, `board_input.*` and `text.*` are copied
unchanged from tinyarcana (61a031f); `provision.*` and the Wi-Fi loop from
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

The REST surface is `backend/src/api/tasksRest.ts` in the septena repo, and
sign-in is the device code flow (`/v1/auth/device/start` + `/poll`, ADR
0016). The orb holds a full app session: refresh token in NVS namespace
`septena`, access token in RAM. A refresh is a rotation: the new refresh
token is written before anything else. 401 on refresh means signed out, and
the orb shows a new code.

Task rules stay on the server. The orb never decides what is on Today, what
is stuck or what is in Review; it draws what the API returns.

## Generated files

`src/fonts/*.h` and `src/root_ca.h` come from `scripts/build_assets.py`
(Pillow; tinyarcana's `.venv` has it). The root store is the macOS system
keychain, so nothing is downloaded. Cloudflare can serve api.septena.app from
Google Trust Services or Let's Encrypt: keep both families in `ROOTS`.
