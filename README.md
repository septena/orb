# tinyseptena

Your [Septena](https://septena.app) Today as a ring, on the
[Waveshare ESP32-S3-Touch-AMOLED-1.75](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-1.75)
round display (466x466) over Wi-Fi.

## What it shows

One equal ring segment per task on Today, in the app's order (Inbox first).
It works like an advent calendar: each task keeps its slot all day, and a
completed task fills its slot rather than leaving the ring.

| Segment | Means |
| --- | --- |
| your accent, full | done today (on any device) |
| your accent, dim | open |
| amber | on Today 7 days or more |
| hollow | in the Inbox |
| white, breathing | waits in Review (an agent finished it) |

A dot inside the ring marks a task: red overdue, yellow due today, gold
starred. The accent is the one you picked in Septena (Settings, Display).

The middle shows the time, how many tasks are left, and one line of what
needs attention: overdue, due today, Review, then stuck.

## Screens

BOOT steps through three screens; dots at the bottom show which one. The
Inbox has no screen of its own: it is the band at the top of Today, drawn as
grey outlines.

| Screen | Shows | Hold the middle (or BOOT) |
| --- | --- | --- |
| Today | the ring of today's tasks | complete the open task |
| Week ahead | seven boxes from tomorrow, filled by how full each day is; red dot on a deadline | |
| Review | what agents handed back, with the agent's note | accept it |

When the last open task on Today is done, here or on the phone, the orb
plays the app's day-cleared flourish: a comet in your accent that orbits the
ring once. At most once a day.

## Controls

| Input | Action |
| --- | --- |
| touch the ring | pick the item under your finger; slide along the ring to move |
| swipe across the middle | next / previous item |
| tap the middle of the Today ring | open the first open task |
| BOOT | next screen |
| hold BOOT | same as holding the middle; on a screen with nothing to act on, 5 s opens Wi-Fi setup |
| PWR | back to the Today ring; on the Today ring, refresh |

Left alone for 20 s, every screen goes back to the Today ring.

## Sign in

On first start the orb shows an 8-character code. In Septena open Settings,
then **Approve a sign-in**, and enter it. The orb then holds an ordinary app
session. It does not show in Septena's Devices & Access list yet (septena
issue #358), so it cannot be signed out from there.

## Build and flash

Needs [PlatformIO](https://platformio.org/).

```sh
pio run -t upload
```

Fonts (Inter, SIL OFL 1.1) and the TLS roots are generated:

```sh
python3 -m venv .venv && .venv/bin/pip install pillow
.venv/bin/python scripts/build_assets.py
```

Wi-Fi networks can be built in through `src/secrets.h` (copy
`src/secrets.example.h`); otherwise hold BOOT and set it up from a phone.

## Data

The orb talks to `api.septena.app` over TLS: `GET /v1/tasks?view=today`,
`GET /v1/tasks?view=review` and `POST /v1/tasks/<id>/complete`, the same
thin-client API the Apple Watch uses. Titles and area names only; notes are
dropped on the device as the response is parsed.
