# The orb: what it is for

See your day. Know when an agent needs you. Finish things by hand.

The orb is Septena's **desk witness and calm human gate** — an object in physical
space that lets a multi-area operator feel the shape of Today and unblock
background agents without switching windows into their backlog. It is not a
second phone and not a notification lamp.

## Principles

1. **Glance first.** The ring answers "how is today going" from across the desk
   in one consistent advent-calendar segment language at every count. Text is
   for someone who looks closer.
2. **Witness, not scorekeeper.** Completed tasks stay filled on the ring all day,
   letting go of a task gets equal dignity to finishing one, and stopping a Do
   leaves quiet proof that you worked on it. No streaks, no quotas, no guilt
   words, no "0 done".
3. **It speaks up for one thing: something waits for you.** A hand-off or a
   question from an agent. Active background agent work (`Working`) shows only
   as a quiet ambient motion, never a pulse. Everything else is acknowledged,
   not announced: a task done, let go, or added elsewhere shows for 3 seconds
   on an idle ring, then the ring is calm again. Deadlines and Waiting-on-people
   only change the ring. During a Do (O3b) it holds even that: only the count
   changes.
4. **Your hand acts.** Every write is a deliberate gesture. A card that arrives
   can never take a gesture that started before it was visible.
5. **Calm by default.** One pulse per request. No sound. No pulse at night. No
   repeat, no nagging: the count stays on the ring until you deal with it.
6. **The server decides (open Companion API).** The orb is a reference client of
   Septena's Companion Snapshot API (`GET /v1/companion/snapshot`, CD5) — zero
   hardcoded task thresholds, zero hardcoded timezone. Any external hardware
   (TRMNL, e-ink frame, LED matrix, Stream Deck) builds on the same contract.
7. **Never more power than it needs.** A limited session (septena ADR 0034).
   Microphone only while you hold (ADR 0035).

## How it complements other surfaces

| Surface | Physical posture | Job |
|---|---|---|
| **Mac / iOS / iPad / Android / Web** | Foreground window | Clarify (Discuss), plan, edit, inspect agent work, Weekly Sweep, Daily Wrap-up |
| **Mac Float / Live Activity** | In-OS overlay | Keep active `Do` visible while switching apps on that device |
| **Widgets** | OS peek | Scannable top titles, 1-tap check-off, Quick Add door |
| **Apple Watch** | On your body, away from desk | Mobile voice/Scribble capture and quick errands away from your computer |
| **ESP32 Orb** | Fixed physical desk object | Always-on peripheral witness, zero-window-switch agent gate, physical Do anchor, push-to-talk capture, face-down quiet |

## A day with it

| When | Orb |
|---|---|
| Morning | Today's finite ring, what is due or waiting on someone, any overnight agent hand-offs |
| Working | The active Do (shared across every device) with timer ring, or the Today ring quietly reflecting active agent work |
| An agent finishes or asks | One pulse, the title and the note; you hold to accept or tap an answer |
| A thought | Hold, say it, see the words, accept; it is in the Inbox |
| Added by you or an agent | The ring opens a new slot and names the task and who added it |
| An agent suggests a task | One soft glow, then the suggestion with the app's dashed box; its slot stays dashed until you accept it |
| Done or let go elsewhere | Done fills its slot; Let go softly dissolves its slot; both are named for 3 s |
| Evening wrap-up window | Center shifts gently toward what got done today (Done-first) |
| Today cleared | The burst (3 or more done today), after the last task's own DONE moment, then a settled summary of what moved |
| Night | Dim and silent |

## Not for

Task editing, projects and areas, calendars, chat with an agent, weekly sweeps,
approving sign-ins, always-on listening, speaking to you.
