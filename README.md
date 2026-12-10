# Septena Orb (`orb`)

Septena Orb puts your [Septena](https://septena.app) Today on your desk. It
runs on the
[Waveshare ESP32-S3-Touch-AMOLED-1.75](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-1.75),
a round 466×466 display you can buy off the shelf, and talks to your account over
Wi-Fi. Each task is a tile on a ring. You see what is open, what you finished, and
when an agent waits for you in Review.

To buy the board, search for the exact name `ESP32-S3-Touch-AMOLED-1.75`, or see
[where to get it](https://septena.app/orb#get-the-board): AliExpress, Amazon,
Waveshare's store and shops in your country.

The firmware is free and MIT licensed. The orb connects as a companion device on
your account without taking a sync device slot.

<p align="center">
  <img src="docs/screens/today.png" alt="Today face" width="210" />
  <img src="docs/screens/evening.png" alt="Evening Done-first face" width="210" />
  <img src="docs/screens/doing.png" alt="Active Do timer" width="210" />
</p>

## What it shows

One rounded checkbox tile per task on Today, in the app's order (Inbox first).
It works like an advent calendar: each task keeps its slot all day, and a
completed task fills solid in your accent rather than leaving the ring.

| Ring tile | Means |
| --- | --- |
| neutral gray, hollow rounded box | open Today task |
| neutral gray, dashed rounded box | agent proposal in the Inbox (unratified) |
| hollow box + accent corner dot | agent working, or waits for you in Review |
| hollow box + red inner tick | due today or overdue (canonical dark-mode `overdueRedDark`) |
| fading gray outline | aging on Today (smoothly fades to `fadeMinOpacity` over 14 days) |
| your accent, checked rounded box (`✓`) | done today (on any device) |

Tasks stay grouped by area with clean angular gaps separating Inbox and each Area. Selecting or whispering a task shows its **Area** and a gold **star** (`#F5C721`) in the center. The accent follows your Septena account (`Settings ▸ Display`), defaulting to Colorful.

### Home face states

<table>
  <tr>
    <td align="center"><img src="docs/screens/today.png" alt="Today daytime" width="165" /><br /><strong>Daytime Today</strong></td>
    <td align="center"><img src="docs/screens/whisper.png" alt="Ambient whisper" width="165" /><br /><strong>Ambient whisper</strong></td>
    <td align="center"><img src="docs/screens/evening.png" alt="Evening Done-first" width="165" /><br /><strong>Evening Done-first</strong></td>
    <td align="center"><img src="docs/screens/cleared.png" alt="Today is clear" width="165" /><br /><strong>Day cleared</strong></td>
    <td align="center"><img src="docs/screens/doing.png" alt="Active Do" width="165" /><br /><strong>Active Do</strong></td>
  </tr>
</table>

- **Daytime Today:** Quiet clock at the top, open count and white `of X` in the
  center, and up to two stacked notices at the bottom:
  1. Agent attention (`X to review`, `X questions`, or `X need you` when both
     are waiting), else `X agent working`.
  2. Deadlines in your accent (`X overdue`, `X due today`, or
     `X overdue, Y due`), else `X waiting` (delegated), else the next upcoming
     deadline (`Next: …`).
- **Ambient whisper:** Every 10 minutes on an idle daytime Today face (never
  during active `Do`, Evening Done-first, Quiet hours, or within 60 s of a
  touch), the center does a silent 700 ms cross-fade (no radial wave) to surface
  one actionable open task for 25 s. It cycles through starred → overdue →
  due today → open Today tasks while skipping `Waiting on`. The rest
  of the ring fades calmly into the background while the highlighted task gleams
  with an outer white arc; tap the center to open it straight into `Task` / `Do`.
- **Evening Done-first:** From your account's `dailyReviewTime` (default
  `18:00`) until quiet hours, the center flips to what you finished (`9` in your
  accent, `done • 5 left` below).
- **Day cleared:** Once every Today task is complete on a day with at least
  3 done, the orb plays Septena's accent burst (a ring and sparks exploding from
  the center, at most once a day) after the `DONE` card or stamp of that last
  task, and settles on `Today is clear` + how many moved (`10 done`, never `0 done`).
- **Active `Do`:** Synced with Septena's server `Do` session across every
  device. The task ring becomes a continuous timer ring with the active title
  and remaining/elapsed time. When a planned timer finishes, one calm radial
  wave sweeps across the glass. Tap the center for **Stop for now / Keep
  going**; hold to finish.
- **Quiet hours:** During your account's quiet window (default `23:00–07:00`),
  the display dims to night brightness and suppresses transient interruption
  cards; only the ring and count update silently.

## Interruptions & witness moments

Changes from your phone, Mac, or agents play one unified radial animation on an
idle Today ring, using Septena's canonical rounded-square checkbox and motion
tokens (`src/motion.h`):

<table>
  <tr>
    <td align="center"><img src="docs/screens/witness-done.png" alt="Done witness" width="185" /><br /><strong>Done (4.5 s)</strong></td>
    <td align="center"><img src="docs/screens/witness-added.png" alt="Added witness" width="185" /><br /><strong>Added (4.5 s)</strong></td>
    <td align="center"><img src="docs/screens/witness-letgo.png" alt="Let go witness" width="185" /><br /><strong>Let go (4.5 s)</strong></td>
    <td align="center"><img src="docs/screens/review-card.png" alt="Review arrival card" width="185" /><br /><strong>Review / Question (8 s)</strong></td>
  </tr>
</table>

| Event | Animation & overlay |
| --- | --- |
| Task completed (anywhere) | Slot fills with stamp pulse; outward radial wave across the glass, clockwise circular hold arc, filled rounded-square check, `DONE` + title for 4.5 s |
| Task added (by you or an agent) | New slot grows open; outward radial wave, clockwise hold arc, hollow rounded-square `+`, `ADDED` or `ADDED BY <AGENT>` + title for 4.5 s |
| Task let go (cancelled / swept) | Inward muted radial wave (bezel → center), counterclockwise hold arc, muted hollow rounded-square `–`, `LET GO` + title for 4.5 s |
| Agent hands work over / asks a question | Outward white radial wave, 8 s circular hold arc, card with title and note/question; hold to accept or tap to open Review |

## Screens

`BOOT` (right button) cancels back home when a card or task is open, or toggles
between Today and Review. Left alone for 20 s, any screen returns to Today.

<table>
  <tr>
    <td align="center"><img src="docs/screens/task.png" alt="Selected task" width="185" /><br /><strong>Selected task</strong></td>
    <td align="center"><img src="docs/screens/review.png" alt="Review screen" width="185" /><br /><strong>Review &amp; questions</strong></td>
  </tr>
</table>

| Screen | Shows | Hold the middle (or `BOOT`) |
| --- | --- | --- |
| **Today** | Ring of today's tasks, or the active `Do` session | Finish the selected open task (or active `Do`) |
| **Task** (tap center or ring) | Highlighted slot with area, star, title, deadline, or `Waiting on <person>` | Finish (or accept if in Review); tap center to start `Do` |
| **Review** | Open agent questions (up to 4 options) and hand-offs (`Accept` / `Send back`) | Confirm the chosen row |

## Boot, setup & connection states

<table>
  <tr>
    <td align="center"><img src="docs/screens/boot.png" alt="Boot / Joining Wi-Fi" width="185" /><br /><strong>Boot / Joining Wi-Fi</strong></td>
    <td align="center"><img src="docs/screens/setup.png" alt="Wi-Fi setup" width="185" /><br /><strong>Wi-Fi setup</strong></td>
    <td align="center"><img src="docs/screens/pairing.png" alt="Sign in pairing" width="185" /><br /><strong>Sign in</strong></td>
  </tr>
</table>

| State | Shown on screen |
| --- | --- |
| **Joining Wi-Fi** (`NET_CONNECTING`) | Full-bleed vector Septena dial filling the glass with a quiet clockwise tick shimmer, `Joining Wi-Fi`, and `Hold BOOT 5 s for setup` |
| **Wi-Fi setup** (`NET_SETUP`) | Soft-AP hotspot name, 8-digit password, and captive portal instructions (also configures optional self-hosted server URL) |
| **Setting the clock** (`NET_NO_TIME`) | Septena dial icon, `Setting the clock` while NTP syncs for TLS |
| **Sign in** (`NET_PAIRING`) | Server-rendered QR code (scannable in Septena **Settings ▸ Account ▸ Approve a sign-in ▸ Scan Code**) + 8-character fallback code (refreshes every 10 min) |
| **Loading Today / Offline / Refreshing** | Quiet footer status line at the bottom of the face without hiding your last known ring |

## Controls

| Input | Action |
| --- | --- |
| Touch or slide along the ring | Inspect the task under your finger |
| Swipe across the middle | Next / previous task or review item |
| Tap the middle of Today | Open the first open task; during active `Do`, open `Stop for now` / `Keep going` |
| Tap the middle of a task | Return to Today |
| Double-tap the middle of an open task | Start a server-synced `Do` session |
| Touch a row in Review | Select an option (`Accept`, `Send back`, or a question answer) |
| `PWR` (left) | Step through undone Today tasks or unhandled Review items one by one |
| `BOOT` (right) | Back to Today home if an item/menu is open, otherwise toggle `Today ↔ Review` |
| Hold `BOOT` (right) | Same as holding the middle; when idle with nothing to act on, 5 s opens Wi-Fi setup |

Design background: [docs/PRODUCT.md](docs/PRODUCT.md). Roadmap:
[docs/ROADMAP.md](docs/ROADMAP.md).

## Data & Companion API

The orb talks to `api.septena.app` (or a self-hosted server saved in NVS under
namespace `septena`, key `host`) over TLS using the open Companion Snapshot API:

- **`GET /v1/companion/snapshot`** with `If-None-Match` (`ETag` / `304 Not Modified`)
  delivers Today, active `Do`, agent attention items, typed witness
  events (`done`, `let_go`, `added`), and account preferences (`accent`,
  `posixTz`, `dailyReviewTime`, `quietHours`) in a single call.
- **`/v1/tasks/live`** WebSocket triggers immediate refreshes on changes (polling
  drops from every 30 s to every 2 min while connected).
- **Companion verbs:** `POST /v1/tasks/<id>/{complete,accept,send_back,answer}`
  and `POST /v1/do/{start,stop,complete}`.

Task notes are discarded during parsing; the orb keeps only titles, area names,
dates, and review prompts in RAM.

## Use another display

The firmware builds for one board today. Two ways to run Septena on a different
screen:

- **Add your board to this firmware.** Everything board-specific sits behind a
  `BOARD_*` flag: pins in `src/pin_config.h`, the panel in
  `src/board_display.cpp`, touch and buttons in `src/board_input.cpp`, and a
  build env in `platformio.ini`. Add your flag and env next to
  `BOARD_ROUND_175`. Take every pin from the vendor's schematic or factory
  example, never from a guess: a wrong pin can damage the board. The face is
  drawn for a 466×466 round screen. Open an issue or a pull request with your
  board's name and a link to its schematic.
- **Build your own client.** Any device that speaks HTTPS can read the
  [Companion API](#data--companion-api) below and show Today, Do and Review its
  own way.

## Build, flash & state screenshots

Needs [PlatformIO](https://platformio.org/):

```sh
pio run -t upload
```

Regenerate fonts (Inter, SIL OFL 1.1), motion and visual tokens (`src/motion.h`, `src/tokens.h`), icon, and TLS roots:

```sh
python3 -m venv .venv && .venv/bin/pip install pillow
.venv/bin/python scripts/build_assets.py
```

Wi-Fi credentials can be compiled in via `src/secrets.h` (copy
`src/secrets.example.h`), or configured on-device by holding `BOOT` for 5 s.

Regenerate the round-cutout README screenshots directly from the real firmware
renderer (`src/face.cpp` + `src/text.cpp`), or browse all 15 states interactively
in [docs/screens/index.html](docs/screens/index.html):

```sh
clang++ -std=c++17 -O2 -DBOARD_ROUND_175 -Iscripts/sim -Isrc \
  scripts/render_states.cpp src/face.cpp src/text.cpp -lz -o /tmp/orb_render
/tmp/orb_render docs/screens
```
