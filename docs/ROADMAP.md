# Orb roadmap

One milestone per step. Each step works alone and is tested on the desk before
the next starts. The backend contract is septena
`docs/COMPANION_DEVICES_SPEC.md` (phases CD0 to CD4).

**State on 2026-11-25.** O1, O1b, O2, O3 and the live nudge of O4 are built and
flashed. mz has not tested them yet, so their issues stay open. CD0, CD1 and CD3
are deployed. Not started: the limited session (CD2), O5 to O8.

| Step | What | Needs | Done when |
|---|---|---|---|
| **O0 Base** | Ghost check, day-cleared arc seen running; stale docs fixed | mz on the desk | Both seen by mz |
| **O1 Reviews arrive** | A hand-off pulses, shows title and note, hold to accept; the count stays on home | firmware only | A hand-off is noticed without pressing a button |
| **O1b Tasks added** | A created task opens its slot and is named, with who added it | CD0 | mz adds one on the phone and an agent adds one; both show |
| **O2 Questions arrive** | Question and options; tap to answer; send back | CD1 | A question is answered from the desk |
| **O3 One task now** | Pin the open task; the middle shows it | firmware only | A pin survives a restart and ends when the task is done |
| **O3b Do** | The pin becomes Do, shared with every device: title in the middle, ring as timer (#18) | septena D1 (septena #516) | A Do started on the phone takes the orb, and a hold ends it everywhere |
| **O4 Safe and quick** | Limited session, device list, live nudge | CD2, CD3 | A lost orb can be signed out; a change shows without the 30 s wait |
| **O5 Body** | Turn it face down for quiet; more gestures | sensor bring-up | Quiet works and survives a reboot |
| **O6 Voice capture** | Hold, speak, see the words, accept, Inbox | CD4, audio bring-up | A spoken task is in the Inbox and nothing was stored |
| **O7 Voice answers** | Speak an answer, or why you send back | O2, O6 | |
| **O8 Someone else's desk** | Time zone from the account, updates over Wi-Fi, flash encryption, setup for a stranger, enclosure | O4 | A person who is not mz sets it up alone |

O1 and O3 need nothing from the backend. O4 is required before any orb leaves
mz's desk.

## Rules for O1 and O2

- **Arrival.** A request is new when its key was not in the previous good list.
  The first good list after a boot shows no arrivals.
  A review's key is the task id and its `reviewAt`. A question's key is the task
  id and its turn number, so a second hand-off of the same task is new.
- **Show.** If the orb is idle on the Today ring: one pulse, then a card with
  title and note for 8 seconds. If the orb is in use: only the count changes,
  and the card waits until it is idle. Several at once: one card, "and 2 more",
  and the Review screen opens on a tap.
- **Guard.** The card ignores any touch that was already down, and the first
  second of a new one. A hold that began before is not an accept.
- **Count.** Home shows "N need you" on its own line. It counts every request,
  also when its task is not on Today, and it also shows when Today is clear.
  Overdue and due today keep their line.
- **Night.** From 23:00 to 07:00 only the count changes.
- **Failure.** A failed fetch keeps the last good list and announces nothing.
  An accept that fails says so and leaves the request there.

## Rules for O3b: Do

septena ADR 0041 and `docs/DO_SPEC.md` §7.1 decide this (mz, 2026-11-25). They
reverse two earlier defaults: the pin was on the orb only, and it had no timer.
Until O3b ships, the pin works as before. During a Do a hand-off or question
changes only the count, and nothing that is added or done shows a card.

## Rules for O1b: tasks added

- **What.** The slot grows from nothing while the others make room (0.7 s), in
  the accent. The middle shows "ADDED" or "ADDED BY YOUR AGENT" and the title
  for 2.5 seconds, the same time as the ghost check. A task that is not on Today
  gets the middle text and no slot.
- **Source.** The added feed (septena #430), never a guess from a new id on
  Today: that cannot tell "created" from "moved to Today".
- **Baseline.** The first good list after a boot shows nothing. Tasks added on
  this orb show nothing a second time.
- **Many.** Two or more in one poll: "3 added", "by your agent" when all are.
  One animation, never a queue of thirty.
- **Order.** A review or question first, then done, then added.
- **When.** Idle Today ring only, and not at night. Otherwise the ring just has
  the new slot.

## Voice: what the hardware check found

Read from the vendor schematic and example, not from a running board:

- The board has an ES7210 with two microphones and an ES8311 codec, with a
  connector for a speaker. Whether this unit has a speaker is not known.
- The chip can do a wake word or fixed commands. It cannot transcribe free
  speech, so free speech leaves the orb (septena ADR 0035).
- Speech at 16 kHz, 16-bit, mono is 32 KB per second. 20 seconds is 640 KB,
  which fits in PSRAM.
- **The vendor's pin header disagrees with itself.** `I2S_MCK_IO 16` and
  `MCLKPIN 42` are both the master clock. `I2S_DI_IO` is 10 and `DIPIN` is 8.
  The schematic has GPIO8, 9, 10, 45 on the audio bus, 46 on the amplifier,
  and both 16 and 42 as labels. 45 and 46 are strapping pins. Nobody drives
  an audio pin until the schematic is read net by net and the two are
  reconciled.

## Open questions

| Question | Default |
|---|---|
| What does "needs you" count, also Inbox? | No. Reviews and questions |
| Does it make a sound? | No |
| How long is the card shown? | 8 seconds |
