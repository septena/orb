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

A star on a slot is a starred task. A thin line just inside a slot is its
deadline: short and grey within 7 days, longer and red today, the whole slot
in red when overdue (the apps use red for both).

The accent is the one you picked in Septena (Settings, Display). Under
Colorful, the default, it is Persimmon, the brand color.

The middle shows the time, how many tasks are left, and one line of what is
overdue or due today, else stuck, else
the next deadline this week. Over the time: how many hand-offs and questions
wait for you.

What happens elsewhere shows on an idle ring, one thing at a time:

| What | Shows |
| --- | --- |
| an agent hands work over | a circle opens across the ring; a card with the title and note for 8 s. Hold to accept, tap to open Review |
| an agent asks a question | the same circle and a card with the question; tap to see the answers |
| a task is added by you or an agent | its slot opens; "Added" or "Added by Claude" and the title for 3 s |
| a task is done | its slot fills with the app's stamp ring; "Just done" and the title for 3 s |

At night only the ring and the count change.

## Screens

BOOT steps through three screens; dots at the bottom show which one. The
Inbox has no screen of its own: it is the band at the top of Today, drawn as
grey outlines.

| Screen | Shows | Hold the middle (or BOOT) |
| --- | --- | --- |
| Today | the ring of today's tasks | complete the open task |
| Week ahead | seven boxes from tomorrow, filled by how full each day is; red dot on a deadline | |
| Review | what agents ask and hand back | confirm the chosen row |

When the last open task on Today is done, here or on the phone, the orb
plays the app's day-cleared flourish: a comet in your accent that orbits the
ring once. At most once a day.

A pinned task takes the middle of the Today ring, with the count under it. A
hold there completes it. The pin stays on this orb, survives a restart, and
ends when the task is done or leaves Today.

In Review, a hand-off has Accept and Send back, and a question has its answers
(the first four; the rest are on your phone). Send back from the orb carries no
words.

## Controls

| Input | Action |
| --- | --- |
| touch the ring | pick the item under your finger; slide along the ring to move |
| swipe across the middle | next / previous item |
| tap the middle of the Today ring | open the pinned task, else the first open one |
| tap the middle of an open task | pin it as the one to do now, or unpin it |
| touch a row in Review | choose it (a review starts on Accept) |
| BOOT | next screen |
| hold BOOT | same as holding the middle; on a screen with nothing to act on, 5 s opens Wi-Fi setup (unpin first) |
| PWR | back to the Today ring; on the Today ring, refresh |

What it is for: [docs/PRODUCT.md](docs/PRODUCT.md). What comes next:
[docs/ROADMAP.md](docs/ROADMAP.md).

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

The orb talks to `api.septena.app` over TLS, the thin-client API the Apple
Watch uses: `GET /v1/tasks` with the views `today`, `review`, `questions`,
`completed` and `added` every 30 seconds, `upcoming` every 2 minutes, and
`POST /v1/tasks/<id>/` with `complete`, `accept`, `send_back` and `answer`. It keeps titles, area names, dates and the
agent's review note. A WebSocket (`/v1/tasks/live`) says when something
changed, and the orb then polls every 2 minutes instead. Task notes are dropped as the response is parsed.
