// tinyseptena: Septena's Today as a ring, on the Waveshare
// ESP32-S3-Touch-AMOLED-1.75 round board.
//
//   home  -(touch the ring)-> task -(hold the middle)-> complete -> home
//         -(tap the middle)-> first open task
//   task  -(slide along the ring)-> the task under the finger
//         -(swipe across the middle)-> next / previous task
//         -(tap the open task's segment again, BOOT, or 20 s idle)-> home
//   Buttons: see handleButtons.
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

// While the finger that completed a task is still down, nothing else reacts.
static bool touchUsed = false;
static bool holdArmed = false;
// A finger on the ring: the selection follows its angle.
static bool scrubbing = false;
static bool scrubMoved = false;
static int16_t scrubStartSel = -1;
static uint32_t lastTouchMs = 0;
static const uint32_t TASK_IDLE_MS = 20000;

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

static void goHome() {
  ui.screen = SCREEN_HOME;
  ui.sel = -1;
  ui.hold = 0;
  holdArmed = false;
}

static void openTask(int16_t i) {
  if (i < 0 || i >= snap.count) return;
  ui.screen = SCREEN_TASK;
  ui.sel = i;
  ui.hold = 0;
  holdArmed = false;
  Serial.printf("open: %s\n", snap.tasks[i].title);
}

static int16_t firstOpen() {
  for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) return i;
  return snap.count ? 0 : -1;
}

// The snapshot can reorder; keep the same task selected by id.
static void takeSnapshot() {
  char selId[16] = "";
  if (ui.sel >= 0 && ui.sel < snap.count) strlcpy(selId, snap.tasks[ui.sel].id, sizeof(selId));
  if (!netSnapshot(&snap, snapSeq)) return;
  snapSeq = snap.seq;
  if (!selId[0]) return;
  ui.sel = -1;
  for (uint8_t i = 0; i < snap.count; i++)
    if (strcmp(snap.tasks[i].id, selId) == 0) ui.sel = i;
  if (ui.sel < 0 && ui.screen == SCREEN_TASK) goHome();
}

// The next open task after `from` (wrapping), or -1 when none is open.
static int16_t nextOpen(int16_t from) {
  const int16_t n = snap.count;
  for (int16_t k = 1; k <= n; k++) {
    const int16_t i = (int16_t)((from + k + n) % n);
    if (!snap.tasks[i].done) return i;
  }
  return -1;
}

// The buttons work the ring without touching the glass:
//   BOOT press   home: open the first open task. Task: the next open task.
//   BOOT hold    task: complete it (or accept it from Review); the inner
//                ring fills while you hold. Home: 5 s opens Wi-Fi setup.
//   PWR press    task: back to the ring. Home: refresh now.
// PWR held for seconds powers the board off in hardware; nothing uses it.
static const uint32_t SETUP_HOLD_MS = 5000;
static uint32_t bootSince = 0;      // millis() when BOOT went down, 0 = up
static bool bootUsed = false;       // this hold already did something

static bool handleButtons(const InputFrame &in, uint32_t ms) {
  if (in.aDown && !bootSince) {
    bootSince = ms ? ms : 1;
    bootUsed = false;
    Serial.printf("btn: boot down (state %u, screen %u)\n", snap.state, ui.screen);
  }
  if (in.bPressed) Serial.printf("btn: pwr (state %u, screen %u)\n", snap.state, ui.screen);
  const uint32_t held = bootSince ? ms - bootSince : 0;
  const bool ready = snap.state == NET_READY || snap.state == NET_OFFLINE;
  const bool onTask = ready && ui.screen == SCREEN_TASK && ui.sel >= 0 && ui.sel < snap.count;

  if (in.aDown) {
    if (!bootUsed && onTask && !snap.tasks[ui.sel].done) {
      ui.hold = (float)held / HOLD_COMPLETE_MS;
      if (ui.hold >= 1) {
        Serial.printf("boot held: complete %s\n", snap.tasks[ui.sel].title);
        netComplete(snap.tasks[ui.sel].id);
        ui.hold = 0;
        ui.completedAt = ms;
        bootUsed = true;
      }
    } else if (!bootUsed && !onTask && held >= SETUP_HOLD_MS) {
      Serial.println("boot held: wi-fi setup");
      netToggleSetup();
      bootUsed = true;
    }
    return true;
  }
  if (bootSince) {   // released
    Serial.printf("btn: boot up after %lu ms\n", (unsigned long)held);
    bootSince = 0;
    if (onTask) ui.hold = 0;
    if (!bootUsed && held < 800 && ready) {
      if (onTask) {
        const int16_t i = nextOpen(ui.sel);
        if (i >= 0) openTask(i);
      } else {
        openTask(firstOpen());
      }
    }
    return true;
  }
  if (in.bPressed) {
    if (onTask) goHome();
    else { netRefreshNow(); ui.refreshAt = ms; }
    return true;
  }
  return false;
}

static void handleInput(const InputFrame &in, uint32_t ms) {
  if (handleButtons(in, ms)) return;
  if (snap.state != NET_READY && snap.state != NET_OFFLINE) return;

  if (touchUsed) {
    if (in.touchEnded || !in.touchDown) touchUsed = false;
    return;
  }

  if (in.touchBegan && faceInRing(in.x, in.y)) {
    scrubbing = true;
    scrubMoved = false;
    scrubStartSel = ui.screen == SCREEN_TASK ? ui.sel : -1;
  }
  if (scrubbing) {
    if (in.touchDown) {
      const int16_t i = faceSegmentAt(snap, in.x, in.y);
      if (i >= 0 && (ui.screen != SCREEN_TASK || i != ui.sel)) {
        if (scrubStartSel >= 0 || ui.screen == SCREEN_TASK) scrubMoved = true;
        openTask(i);
      }
    }
    if (in.touchEnded || !in.touchDown) {
      scrubbing = false;
      // Touching the open task's own segment, without sliding off it, closes it.
      if (!scrubMoved && scrubStartSel >= 0 && scrubStartSel == ui.sel) goHome();
    }
    return;
  }

  if (ui.screen == SCREEN_TASK && ui.sel >= 0) {
    const OrbTask &t = snap.tasks[ui.sel];
    if (in.touchBegan) holdArmed = faceInCenter(in.x, in.y) && !t.done;   // in Review: hold accepts
    if (holdArmed && in.touchDown) {
      ui.hold = (float)in.holdMs / HOLD_COMPLETE_MS;
      if (ui.hold >= 1) {
        Serial.printf("complete: %s\n", t.title);
        netComplete(t.id);
        ui.hold = 0;
        holdArmed = false;
        touchUsed = true;
        ui.completedAt = ms;
      }
      return;
    }
    if (in.touchEnded) {
      ui.hold = 0;
      const bool wasHold = holdArmed;
      holdArmed = false;
      if (in.swipeLeft || in.swipeRight) {
        const int16_t n = snap.count;
        openTask((ui.sel + (in.swipeLeft ? 1 : n - 1)) % n);
      }
      // A tap or an early release in the middle stays on the task.
    }
    return;
  }

  // Home.
  if (in.touchEnded && in.tap && faceInCenter(in.x, in.y)) openTask(firstOpen());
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
  if (ui.screen == SCREEN_TASK && !in.touchDown && ms - lastTouchMs > TASK_IDLE_MS) goHome();

  // A moment after a completion, go back to the ring.
  if (ui.completedAt && ms - ui.completedAt > 900) {
    ui.completedAt = 0;
    goHome();
  }

  static uint32_t lastFrame = 0, wakeUntil = 0;
  if (in.touchBegan || in.aDown || in.bPressed) wakeUntil = ms + 15000;
  // Fast while a finger is down or something breathes; slow at rest.
  const bool busy = in.touchDown || in.aDown || ui.hold > 0 || (ui.refreshAt && ms - ui.refreshAt < 1600) || ui.completedAt || snap.reviewCount;
  const uint32_t frameMs = busy ? 33 : 250;
  if (ms - lastFrame < frameMs) { delay(4); return; }
  lastFrame = ms;

  applyBrightness((int32_t)(wakeUntil - ms) > 0 ? BRIGHT_DAY : brightnessFor(time(nullptr)));
  faceDraw(snap, ui, ms);
  gfx->flush();
}
