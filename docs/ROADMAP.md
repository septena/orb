# Orb roadmap

One milestone per step. Each step works alone and is tested on the desk before
the next starts. The backend contract is septena
`docs/COMPANION_DEVICES_SPEC.md` (phases CD0 to CD6).

**State on 2026-11-29.** O1, O1b, O2, O3 and the live nudge of O4 are built and
flashed (awaiting mz's desk test to close their issues). CD0, CD1, CD3 and Do D1
(`septena#516`) are deployed, so **O3b (`#18`) is unblocked**. Added **O3c**
(`#21`–`#28`) and backend **CD5** (`septena#979`) / **CD6** (`septena#980`) to
move the orb onto one clean, hackable Companion Snapshot API and align the desk
face with Septena's anti-guilt witness psychology. Not started: CD2 (`#358`),
CD5, CD6, O3b, O3c, O5 to O8.

| Step | What | Needs | Done when |
|---|---|---|---|
| **O0 Base** | Ghost check, day-cleared arc seen running; stale docs fixed (`#1`) | mz on the desk | Both seen by mz |
| **O1 Reviews arrive** | A hand-off pulses, shows title and note, hold to accept; the count stays on home (`#2`–`#4`) | firmware only | A hand-off is noticed without pressing a button |
| **O1b Tasks added** | A created task opens its slot and is named, with who added it (`#17`) | CD0 | mz adds one on the phone and an agent adds one; both show |
| **O2 Questions arrive** | Question and options; tap to answer; send back (`#5`, `#6`) | CD1 | A question is answered from the desk |
| **O3 One task now** | Pin the open task; the middle shows it (`#7`, superseded by `#18`) | firmware only | A pin survives a restart and ends when the task is done |
| **O3b Do** | The pin becomes Do, shared with every device: title in the middle, ring as timer (`#18`) | septena D1 (`septena#516`, done) | A Do started on the phone takes the orb, and a hold ends it everywhere |
| **O3c Companion API & calm witness** | Adopt single-call Snapshot API + ETag + configurable host (`#21`), heavy-day proportional ring (`#22`), guilt-free copy & settled day-cleared face (`#23`), evening Done-first posture (`#24`), ambient `Working` agent indicator (`#25`), `Let go` witness (`#26`), `Worked on today` mark (`#27`), `Waiting on` people (`#28`) | `#22`–`#24` firmware only; `#21`, `#25`–`#28` need CD5 (`septena#979`) | Zero local task thresholds or hardcoded TZ; desk calmly witnesses Done, Let go, Worked on, and active agent work |
| **O4 Safe and quick** | Limited session (`#8`), device list, live nudge (`#9`) | CD2 (`septena#358`), CD3 | A lost orb can be signed out; a change shows without the 30 s wait |
| **O5 Body** | Turn it face down for quiet; more gestures (`#10`) | sensor bring-up | Quiet works and survives a reboot |
| **O6 Voice capture** | Hold, speak, see the words, accept, Inbox (`#11`, `#12`) | CD4 (`septena#426`), audio bring-up | A spoken task is in the Inbox and nothing was stored |
| **O7 Voice answers** | Speak an answer, or why you send back (`#13`) | O2, O6 | |
| **O8 Someone else's desk** | Time zone from the account (`#14`, also covered by `#21`), updates over Wi-Fi (`#15`), flash encryption (`#16`), setup for a stranger, enclosure | O4, CD5 | A person who is not mz sets it up alone |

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
  for 3 seconds, the same time as the ghost check. A task that is not on Today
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

## Rules for O6 and O7: voice

septena ADR 0035 and `COMPANION_DEVICES_SPEC.md` §5 decide the privacy side.
These rules decide the firmware side.

- **Bring-up first (`#11`).** Microphones only. No speaker, no network. Read the
  schematic net by net and settle the master clock (16 or 42) and DI (10 or 8)
  first. Diff the audio pins against the known-good map. Check for overlap with
  I2C, power, touch and the strapping pins GPIO45 and 46. Do it on a spare
  board if one exists. Done when serial shows a level meter that follows a
  voice, and the Today face still runs.
- **Hold to record.** Samples are taken only while a deliberate hold is down.
  A touch that began before the screen changed does not start a recording. No
  wake word. No fixed-command mode.
- **Visible.** The whole screen shows that the mic is on, with the elapsed
  time. The ring does not show Today during a recording.
- **Limits.** 16 kHz, 16-bit, mono, PSRAM only. Stop at 20 seconds. A hold
  shorter than 0.5 seconds is a cancel. The firmware trims silence at the start
  and end and removes the DC offset. The gain is fixed.
- **Upload.** Open the TLS connection when the hold starts. Send one
  `POST /v1/voice/transcribe` when the hold ends. Free the buffer when the
  request ends, whatever the result.
- **Confirm.** The orb shows the text and the language. A hold accepts. A tap or
  8 seconds of silence cancels. Nothing is written before an accept. Accept
  creates one task in the Inbox (`#12`). Inbox stays a band on Today and never
  a screen of its own.
- **Answer (`#13`).** The same flow, with the text sent as the free-text
  answer to a question, or as the note on a send-back.
- **Failure.** No Wi-Fi, a 4xx or a timeout: say so in one line, keep nothing,
  go back to the face. Voice off for the account: the hold does nothing and the
  orb says "Turn on voice in Septena". Never retry with the old audio.
- **Night.** No change. The user starts a recording, so night rules do not apply.
- **No stored audio.** Not in flash, not in NVS, not in a log line. Logs say
  duration and result only.
- **Blocked by.** CD4 (`septena#426`), CD2 (`#358`), the ADR 0009 price decision
  and the provider-terms check.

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
