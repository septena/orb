// tinyseptena: Septena on the Waveshare ESP32-S3-Touch-AMOLED-1.75 round board.
//
// Three screens, stepped through with BOOT: Today, Week ahead, Review. (The
// Inbox is the band at the top of Today, not a place of its own.)
//
//   Today   the ring of today's tasks. Touch the ring to open the task under
//           the finger (slide to move); hold the middle to complete it.
//   Week    seven boxes from tomorrow. Touch the ring to pick a day.
//   Review  what agents handed back. Touch the ring to pick one; hold the
//           middle to accept it.
//
// Buttons:
//   BOOT press   the next screen.
//   BOOT hold    the same as holding the middle (complete, accept);
//                on a screen with nothing to act on, 5 s opens Wi-Fi setup.
//   PWR press    back to the Today ring; on the Today ring, refresh.
// PWR held for seconds powers the board off in hardware; nothing uses it.
//
// The ring is scrubbed, not tapped: 30-odd segments are too narrow for a tap
// at the panel's edge, and a finger that rolls a few pixels stops being a
// tap. Touching the ring selects the segment under the finger and follows it
// until the finger lifts.
//
// The Arduino loop draws; septena.cpp does the network on its own task.
#include <Arduino.h>
#include <time.h>

#include "board_display.h"
#include "board_input.h"
#include "config.h"
#include "face.h"
#include "septena.h"

static Snapshot snap;
static uint32_t snapSeq = 0xFFFFFFFF;
static UiState ui;

// While the finger or button that finished something is still down,
// nothing else reacts.
static bool touchUsed = false;
static bool holdArmed = false;
static bool scrubbing = false;
static bool scrubMoved = false;
static int16_t scrubStartSel = -1;
static uint32_t lastTouchMs = 0;
static const uint32_t TASK_IDLE_MS = 20000;
static const uint32_t SETUP_HOLD_MS = 5000;
static uint32_t bootSince = 0;      // millis() when BOOT went down, 0 = up
static bool bootUsed = false;       // this hold already did something

static uint8_t appliedBrightness = 0;
static void applyBrightness(uint8_t b) {
  if (b == appliedBrightness) return;
  appliedBrightness = b;
  boardSetBrightness(b);
}

static uint8_t brightnessFor(time_t now) {
  if (now < 1700000000) return BRIGHT_DAY;
  struct tm t;
  localtime_r(&now, &t);
  const bool night = NIGHT_FROM_H > NIGHT_TO_H
                         ? (t.tm_hour >= NIGHT_FROM_H || t.tm_hour < NIGHT_TO_H)
                         : (t.tm_hour >= NIGHT_FROM_H && t.tm_hour < NIGHT_TO_H);
  return night ? BRIGHT_NIGHT : BRIGHT_DAY;
}

// ---------------- The current screen's list ----------------

static uint8_t ringCount() {
  switch (ui.view) {
    case VIEW_WEEK: return snap.weekValid ? 7 : 0;
    case VIEW_REVIEW: return snap.reviewN;
    default: return snap.count;
  }
}

static int16_t &selection() {
  switch (ui.view) {
    case VIEW_WEEK: return ui.weekSel;
    case VIEW_REVIEW: return ui.reviewSel;
    default: return ui.sel;
  }
}

// The task a hold acts on, or nullptr.
static const OrbTask *holdTarget() {
  switch (ui.view) {
    case VIEW_REVIEW:
      return ui.reviewSel >= 0 && ui.reviewSel < snap.reviewN ? &snap.review[ui.reviewSel].t : nullptr;
    case VIEW_TODAY:
      return ui.sel >= 0 && ui.sel < snap.count ? &snap.tasks[ui.sel] : nullptr;
    default:
      return nullptr;
  }
}

// Tasks this orb completed itself, so their echo is not mistaken for
// another device's completion. A ring of the last eight.
static char localDone[8][16];
static uint8_t localDoneAt = 0;

static bool isLocalDone(const char *id) {
  for (uint8_t i = 0; i < 8; i++) if (strcmp(localDone[i], id) == 0) return true;
  return false;
}

static void holdDone(uint32_t ms) {
  const OrbTask *t = holdTarget();
  if (!t || t->done) return;
  strlcpy(localDone[localDoneAt++ % 8], t->id, 16);
  Serial.printf("hold: complete %s\n", t->title);
  netComplete(t->id);
  ui.hold = 0;
  if (ui.view == VIEW_TODAY) ui.completedAt = ms;
}

static void goToday() {
  ui.view = VIEW_TODAY;
  ui.sel = -1;
  ui.hold = 0;
  holdArmed = false;
}

static void select(int16_t i) {
  if (i < 0 || i >= ringCount()) return;
  selection() = i;
  ui.hold = 0;
  holdArmed = false;
}

static int16_t firstOpen() {
  for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) return i;
  return snap.count ? 0 : -1;
}

// The snapshot can reorder; keep the same item selected by id.
static void takeSnapshot() {
  char today[16] = "", review[16] = "";
  if (ui.sel >= 0 && ui.sel < snap.count) strlcpy(today, snap.tasks[ui.sel].id, 16);
  if (ui.reviewSel >= 0 && ui.reviewSel < snap.reviewN) strlcpy(review, snap.review[ui.reviewSel].t.id, 16);
  static uint8_t lastOpen = 0xFF;
  static char celebratedDay[11] = "";
  // Open ids before the new snapshot, to see which became done elsewhere.
  static char prevOpen[MAX_TASKS][16];
  static uint8_t prevOpenN = 0;
  prevOpenN = 0;
  if (snap.fetchedMs)
    for (uint8_t i = 0; i < snap.count; i++)
      if (!snap.tasks[i].done) strlcpy(prevOpen[prevOpenN++], snap.tasks[i].id, 16);
  if (!netSnapshot(&snap, snapSeq)) return;
  snapSeq = snap.seq;
  uint8_t ghosts = 0;
  for (uint8_t i = 0; i < snap.count; i++) {
    const OrbTask &t = snap.tasks[i];
    if (!t.done || isLocalDone(t.id)) continue;
    for (uint8_t k = 0; k < prevOpenN; k++) {
      if (strcmp(prevOpen[k], t.id) != 0) continue;
      if (!ghosts) strlcpy(ui.ghostTitle, t.title, sizeof(ui.ghostTitle));
      if (ghosts < 6) strlcpy(ui.ghostIds[ghosts++], t.id, 16);
      break;
    }
  }
  if (ghosts) {
    ui.ghostN = ghosts;
    ui.ghostAt = millis() ? millis() : 1;
    Serial.printf("done elsewhere: %s%s\n", ui.ghostTitle, ghosts > 1 ? " and more" : "");
  }
  // Inbox zero is Today cleared. The last open task done, on this orb or
  // on the phone, plays the app's day-cleared arc, at most once a day.
  if (snap.fetchedMs) {
    uint8_t open = 0;
    for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) open++;
    if (lastOpen != 0xFF && lastOpen > 0 && open == 0 && snap.count > 0 &&
        strcmp(celebratedDay, snap.today) != 0) {
      strlcpy(celebratedDay, snap.today, sizeof(celebratedDay));
      goToday();
      ui.clearedAt = millis() ? millis() : 1;
      Serial.println("today cleared");
    }
    lastOpen = open;
  }
  if (today[0]) {
    ui.sel = -1;
    for (uint8_t i = 0; i < snap.count; i++) if (strcmp(snap.tasks[i].id, today) == 0) ui.sel = i;
  }
  if (review[0])
    for (uint8_t i = 0; i < snap.reviewN; i++) if (strcmp(snap.review[i].t.id, review) == 0) ui.reviewSel = i;
  if (ui.reviewSel >= snap.reviewN) ui.reviewSel = 0;
}

// ---------------- Buttons ----------------

static bool handleButtons(const InputFrame &in, uint32_t ms) {
  if (in.aDown && !bootSince) {
    bootSince = ms ? ms : 1;
    bootUsed = false;
  }
  const uint32_t held = bootSince ? ms - bootSince : 0;
  const bool ready = snap.state == NET_READY || snap.state == NET_OFFLINE;
  const OrbTask *target = ready ? holdTarget() : nullptr;
  const bool canHold = target && !target->done;

  if (in.aDown) {
    if (!bootUsed && canHold && held > 250) {
      ui.hold = (float)(held - 250) / HOLD_COMPLETE_MS;
      if (ui.hold >= 1) { holdDone(ms); bootUsed = true; }
    } else if (!bootUsed && !canHold && held >= SETUP_HOLD_MS) {
      Serial.println("boot held: wi-fi setup");
      netToggleSetup();
      bootUsed = true;
    }
    return true;
  }
  if (bootSince) {   // released
    bootSince = 0;
    ui.hold = 0;
    if (!bootUsed && held < 600 && ready) {
      ui.view = (View)((ui.view + 1) % VIEW_COUNT);
      if (ui.view == VIEW_TODAY) ui.sel = -1;
      Serial.printf("view: %u\n", ui.view);
      if (ui.view != VIEW_TODAY) netRefreshNow();
    }
    return true;
  }
  if (in.bPressed) {
    if (ui.view != VIEW_TODAY || ui.sel >= 0) goToday();
    else { netRefreshNow(); ui.refreshAt = ms; }
    return true;
  }
  return false;
}

// ---------------- Touch ----------------

static void handleInput(const InputFrame &in, uint32_t ms) {
  if (handleButtons(in, ms)) return;
  if (snap.state != NET_READY && snap.state != NET_OFFLINE) return;

  if (touchUsed) {
    if (in.touchEnded || !in.touchDown) touchUsed = false;
    return;
  }

  const uint8_t n = ringCount();
  int16_t &sel = selection();

  if (in.touchBegan && faceInRing(in.x, in.y) && n) {
    scrubbing = true;
    scrubMoved = false;
    scrubStartSel = sel;
  }
  if (scrubbing) {
    if (in.touchDown) {
      const int16_t i = faceSegmentAt(n, in.x, in.y);
      if (i >= 0 && i != sel) {
        if (scrubStartSel >= 0) scrubMoved = true;
        select(i);
      }
    }
    if (in.touchEnded || !in.touchDown) {
      scrubbing = false;
      // Today: touching the open task's own segment, without sliding off
      // it, closes it.
      if (ui.view == VIEW_TODAY && !scrubMoved && scrubStartSel >= 0 && scrubStartSel == ui.sel) ui.sel = -1;
    }
    return;
  }

  const OrbTask *target = holdTarget();
  if (in.touchBegan) holdArmed = faceInCenter(in.x, in.y) && target && !target->done;
  if (holdArmed && in.touchDown) {
    ui.hold = (float)in.holdMs / HOLD_COMPLETE_MS;
    if (ui.hold >= 1) {
      holdDone(ms);
      holdArmed = false;
      touchUsed = true;
    }
    return;
  }
  if (in.touchEnded) {
    ui.hold = 0;
    holdArmed = false;
    if ((in.swipeLeft || in.swipeRight) && n && (ui.view != VIEW_TODAY || ui.sel >= 0)) {
      select((int16_t)((sel + (in.swipeLeft ? 1 : n - 1)) % n));
    } else if (in.tap && faceInCenter(in.x, in.y) && ui.view == VIEW_TODAY && ui.sel < 0) {
      select(firstOpen());
    }
  }
}

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== tinyseptena ===");
  if (!boardDisplayBegin()) Serial.println("display init failed");
  boardInputBegin();
  applyBrightness(BRIGHT_DAY);
  gfx->clear(0);
  gfx->flush();
  faceBegin();
  netBegin();
}

void loop() {
  const uint32_t ms = millis();
  InputFrame in;
  boardInputPoll(&in);
  takeSnapshot();
  handleInput(in, ms);

  if (in.touchDown || in.touchBegan || in.aDown || in.bPressed) lastTouchMs = ms;
  // Left alone, every screen drifts back to the Today ring.
  if ((ui.view != VIEW_TODAY || ui.sel >= 0) && !in.touchDown && !in.aDown &&
      ms - lastTouchMs > TASK_IDLE_MS)
    goToday();

  // A moment after a completion on Today, go back to the ring.
  if (ui.completedAt && ms - ui.completedAt > 900) {
    ui.completedAt = 0;
    ui.sel = -1;
  }

  static uint32_t lastFrame = 0, wakeUntil = 0;
  if (in.touchBegan || in.aDown || in.bPressed) wakeUntil = ms + 15000;
  // Fast while a finger is down or something breathes; slow at rest.
  const bool busy = in.touchDown || in.aDown || ui.hold > 0 || ui.completedAt || faceCelebrating(ui, ms) || faceGhosting(ui, ms) ||
                    (ui.refreshAt && ms - ui.refreshAt < 1600) || snap.reviewN;
  const uint32_t frameMs = busy ? 33 : 250;
  if (ms - lastFrame < frameMs) { delay(4); return; }
  lastFrame = ms;

  applyBrightness((int32_t)(wakeUntil - ms) > 0 ? BRIGHT_DAY : brightnessFor(time(nullptr)));
  faceDraw(snap, ui, ms);
  gfx->flush();
}
