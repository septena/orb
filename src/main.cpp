// tinyseptena: Septena on the Waveshare ESP32-S3-Touch-AMOLED-1.75 round board.
//
// Three screens, stepped through with BOOT: Today, Week ahead, Review. (The
// Inbox is the band at the top of Today, not a place of its own.)
//
//   Today   the ring of today's tasks. Touch the ring to open the task under
//           the finger (slide to move); hold the middle to complete it; tap
//           the middle to pin it as the one to do now.
//   Week    seven boxes from tomorrow. Touch the ring to pick a day.
//   Review  what agents ask and hand back. Touch the ring to pick one; tap a
//           row to choose, hold the middle to confirm.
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
#include <Preferences.h>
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
  if (faceCard(ui)) {
    for (uint8_t i = 0; i < snap.reviewN; i++)
      if (strcmp(snap.review[i].t.id, ui.cardId) == 0)
        return snap.review[i].question ? nullptr : &snap.review[i].t;   // a question is tapped, then answered
    return nullptr;
  }
  switch (ui.view) {
    case VIEW_REVIEW:
      if (ui.reviewSel < 0 || ui.reviewSel >= snap.reviewN) return nullptr;
      // A question takes no hold until a row is picked.
      if (snap.review[ui.reviewSel].question && ui.pick < 0) return nullptr;
      return &snap.review[ui.reviewSel].t;
    case VIEW_TODAY:
      if (ui.sel < 0 && facePinned(snap, ui) >= 0) return &snap.tasks[facePinned(snap, ui)];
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

// Arrivals that have not been shown yet.
static uint8_t reviewWaiting = 0;       // hand-offs
static uint32_t addedWaiting = 0;       // millis() of the last new task, 0 = none
static const uint32_t CARD_MS = 8000;
static const uint32_t CARD_GUARD_MS = 1000;   // the card takes no touch before this
static const uint32_t CARD_DONE_MS = 1200;
static const uint32_t IDLE_MS = 1500;
static const uint32_t ADDED_STALE_MS = 5 * 60 * 1000;

static int16_t cardIndex() {
  for (uint8_t i = 0; i < snap.reviewN; i++) if (strcmp(snap.review[i].t.id, ui.cardId) == 0) return i;
  return -1;
}

static void endCard() {
  ui.cardAt = 0;
  ui.cardDoneAt = 0;
  ui.hold = 0;
}

static void holdDone(uint32_t ms) {
  const OrbTask *t = holdTarget();
  if (!t || t->done) return;
  const ReviewItem *r = ui.view == VIEW_REVIEW && !faceCard(ui) ? &snap.review[ui.reviewSel] : nullptr;
  if (r && r->question) {
    Serial.printf("hold: answer %d %s\n", ui.pick, t->title);
    netAnswer(t->id, ui.pick);
  } else if (r && ui.pick == 1) {
    Serial.printf("hold: send back %s\n", t->title);
    netSendBack(t->id);
  } else {
    strlcpy(localDone[localDoneAt++ % 8], t->id, 16);
    Serial.printf("hold: complete %s\n", t->title);
    netComplete(t->id);
  }
  ui.pick = -1;
  ui.hold = 0;
  if (faceCard(ui)) ui.cardDoneAt = ms ? ms : 1;
  else if (ui.view == VIEW_TODAY) ui.completedAt = ms;
}

static void goToday() {
  endCard();
  ui.view = VIEW_TODAY;
  ui.sel = -1;
  ui.hold = 0;
  holdArmed = false;
}

static void select(int16_t i) {
  if (i < 0 || i >= ringCount()) return;
  if (selection() != i) ui.pick = -1;
  selection() = i;
  ui.hold = 0;
  holdArmed = false;
}

// The pin is this orb's own and survives a restart.
static void setPin(const char *id) {
  if (strcmp(ui.pinId, id) == 0) return;
  strlcpy(ui.pinId, id, sizeof(ui.pinId));
  Preferences p;
  p.begin("orb", false);
  if (id[0]) p.putString("pin", id);
  else p.remove("pin");
  p.end();
  Serial.printf("pin: %s\n", id[0] ? id : "none");
}

static int16_t firstOpen() {
  for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) return i;
  return snap.count ? 0 : -1;
}

// Names the request the Review screen is on.
static void reviewKey(char *out, size_t cap) {
  out[0] = 0;
  if (ui.reviewSel < 0 || ui.reviewSel >= snap.reviewN) return;
  const ReviewItem &r = snap.review[ui.reviewSel];
  snprintf(out, cap, "%s:%s:%u:%d", r.t.id, r.key, r.turnSeq, r.question);
}

// The snapshot can reorder; keep the same item selected by id.
static void takeSnapshot() {
  char keyBefore[64];
  reviewKey(keyBefore, sizeof(keyBefore));
  char today[16] = "", review[16] = "";
  if (ui.sel >= 0 && ui.sel < snap.count) strlcpy(today, snap.tasks[ui.sel].id, 16);
  if (ui.reviewSel >= 0 && ui.reviewSel < snap.reviewN) strlcpy(review, snap.review[ui.reviewSel].t.id, 16);
  static uint8_t lastOpen = 0xFF;
  static char celebratedDay[11] = "";
  // Today before the new snapshot, to see what became done or came in.
  static char prevIds[MAX_TASKS][16];
  static bool prevDone[MAX_TASKS];
  static uint8_t prevN = 0;
  char prevDay[11];
  const bool hadToday = snap.fetchedMs != 0;
  strlcpy(prevDay, snap.today, sizeof(prevDay));
  prevN = 0;
  if (hadToday)
    for (uint8_t i = 0; i < snap.count; i++, prevN++) {
      strlcpy(prevIds[prevN], snap.tasks[i].id, 16);
      prevDone[prevN] = snap.tasks[i].done;
    }
  if (!netSnapshot(&snap, snapSeq)) return;
  snapSeq = snap.seq;
  const uint32_t now = millis() ? millis() : 1;
  uint8_t ghosts = 0, fills = 0, grows = 0;
  if (hadToday && strcmp(prevDay, snap.today) == 0)
    for (uint8_t i = 0; i < snap.count; i++) {
      const OrbTask &t = snap.tasks[i];
      int16_t was = -1;
      for (uint8_t k = 0; k < prevN; k++) if (strcmp(prevIds[k], t.id) == 0) { was = k; break; }
      if (was < 0) {
        if (!t.done && grows < 6) strlcpy(ui.growIds[grows++], t.id, 16);
        continue;
      }
      if (!t.done || prevDone[was]) continue;
      if (fills < 6) strlcpy(ui.fillIds[fills++], t.id, 16);
      if (isLocalDone(t.id)) continue;
      if (!ghosts) strlcpy(ui.ghostTitle, t.title, sizeof(ui.ghostTitle));
      if (ghosts < 6) strlcpy(ui.ghostIds[ghosts++], t.id, 16);
    }
  if (fills) { ui.fillN = fills; ui.fillAt = now; }
  if (grows) { ui.growN = grows; ui.growAt = now; }
  if (ghosts) {
    ui.ghostN = ghosts;
    ui.ghostAt = now;
    Serial.printf("done elsewhere: %s%s\n", ui.ghostTitle, ghosts > 1 ? " and more" : "");
  }
  // The pin ends when its task is done or leaves Today.
  if (ui.pinId[0] && snap.fetchedMs && facePinned(snap, ui) < 0) setPin("");
  // Arrivals wait here until the ring is idle (showArrivals).
  static uint32_t reviewSeen = 0, addedSeen = 0;
  if (snap.reviewNew.seq != reviewSeen) {
    reviewSeen = snap.reviewNew.seq;
    reviewWaiting = snap.reviewNew.n;
  }
  if (snap.addedNew.seq != addedSeen) {
    addedSeen = snap.addedNew.seq;
    addedWaiting = now;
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
  // A pick belongs to the request it was made on. Another request in its
  // place, or the same task asking again, starts without one, and a hold that
  // was under way is dropped.
  char key[64] = "";
  reviewKey(key, sizeof(key));
  if (strcmp(key, keyBefore) != 0) {
    ui.pick = -1;
    if (ui.view == VIEW_REVIEW) {
      ui.hold = 0;
      holdArmed = false;
      if (bootSince) bootUsed = true;
    }
  }
}
}

// Shows what arrived, one thing at a time, only on an idle Today ring and
// never at night: then the ring and the count say it.
static void showArrivals(uint32_t ms, bool touching, bool night) {
  if (faceCard(ui)) {
    const int16_t i = cardIndex();
    const bool over = ui.cardDoneAt ? ms - ui.cardDoneAt > CARD_DONE_MS
                                    : ms - ui.cardAt > CARD_MS && !touching && ui.hold <= 0;
    if (i < 0 || over) endCard();   // i < 0: accepted or sent back elsewhere
    return;
  }
  if (night) { reviewWaiting = 0; addedWaiting = 0; return; }
  if (addedWaiting && ms - addedWaiting > ADDED_STALE_MS) addedWaiting = 0;
  const bool idle = (snap.state == NET_READY || snap.state == NET_OFFLINE) && ui.view == VIEW_TODAY &&
                    ui.sel < 0 && !touching && ms - lastTouchMs > IDLE_MS &&
                    !faceGhosting(ui, ms) && !faceAdding(ui, ms) && !faceCelebrating(ui, ms);
  if (!idle) return;
  if (reviewWaiting) {
    strlcpy(ui.cardId, snap.reviewNew.id, sizeof(ui.cardId));
    ui.cardN = reviewWaiting;
    reviewWaiting = 0;
    const int16_t i = cardIndex();
    if (i < 0 || snap.review[i].t.done) return;
    ui.cardAt = ms ? ms : 1;
    ui.cardDoneAt = 0;
    ui.hold = 0;
    Serial.printf("card: %s\n", snap.review[i].t.title);
  } else if (addedWaiting) {
    addedWaiting = 0;
    strlcpy(ui.addTitle, snap.addedNew.title, sizeof(ui.addTitle));
    strlcpy(ui.addWho, snap.addedNew.who, sizeof(ui.addWho));
    ui.addN = snap.addedNew.n;
    ui.addAt = ms ? ms : 1;
  }
}

// The card opens its task on the Review screen.
static void openCard() {
  const int16_t i = cardIndex();
  endCard();
  if (i < 0) return;
  ui.view = VIEW_REVIEW;
  ui.reviewSel = i;
  ui.pick = -1;
  holdArmed = false;
}

// ---------------- Buttons ----------------

static bool handleButtons(const InputFrame &in, uint32_t ms) {
  if (in.aDown && !bootSince) {
    bootSince = ms ? ms : 1;
    bootUsed = faceCard(ui) && ms - ui.cardAt < CARD_GUARD_MS;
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
    if (!bootUsed && held < 600 && ready && faceCard(ui)) {
      openCard();
    } else if (!bootUsed && held < 600 && ready) {
      ui.view = (View)((ui.view + 1) % VIEW_COUNT);
      ui.pick = -1;
      if (ui.view == VIEW_TODAY) ui.sel = -1;
      Serial.printf("view: %u\n", ui.view);
      if (ui.view != VIEW_TODAY) netRefreshNow();
    }
    return true;
  }
  if (in.bPressed) {
    if (ui.view != VIEW_TODAY || ui.sel >= 0 || faceCard(ui)) goToday();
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

  // A card that came up under a moving hand takes nothing from it.
  if (in.touchBegan && faceCard(ui) && ms - ui.cardAt < CARD_GUARD_MS) {
    touchUsed = true;
    return;
  }

  const uint8_t n = ringCount();
  int16_t &sel = selection();

  if (in.touchBegan && faceInRing(in.x, in.y) && n) {
    endCard();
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

  // A press on a row picks it at once, so a hold there confirms that row and
  // never another one.
  if (in.touchBegan && ui.view == VIEW_REVIEW && n && !snap.review[ui.reviewSel].t.done) {
    const int8_t row = faceChoiceAt(snap.review[ui.reviewSel], in.x, in.y);
    if (row >= 0) ui.pick = row;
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
    if (faceCard(ui)) {
      if (in.tap && faceInCenter(in.x, in.y) && !ui.cardDoneAt) openCard();
    } else if ((in.swipeLeft || in.swipeRight) && n && (ui.view != VIEW_TODAY || ui.sel >= 0)) {
      select((int16_t)((sel + (in.swipeLeft ? 1 : n - 1)) % n));
    } else if (in.tap && faceInCenter(in.x, in.y) && ui.view == VIEW_TODAY) {
      if (ui.sel < 0) {
        const int16_t pinned = facePinned(snap, ui);
        select(pinned >= 0 ? pinned : firstOpen());
      } else if (!snap.tasks[ui.sel].done) {
        // A tap on the open task pins it as the one to do now, or unpins it.
        const char *id = snap.tasks[ui.sel].id;
        const bool on = strcmp(ui.pinId, id) != 0;
        setPin(on ? id : "");
        if (on) goToday();
      }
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
  {
    Preferences p;
    p.begin("orb", true);
    strlcpy(ui.pinId, p.getString("pin", "").c_str(), sizeof(ui.pinId));
    p.end();
  }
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

  showArrivals(ms, in.touchDown || in.aDown, brightnessFor(time(nullptr)) == BRIGHT_NIGHT);

  // A moment after a completion on Today, go back to the ring.
  if (ui.completedAt && ms - ui.completedAt > 900) {
    ui.completedAt = 0;
    ui.sel = -1;
  }

  static uint32_t lastFrame = 0, wakeUntil = 0;
  if (in.touchBegan || in.aDown || in.bPressed) wakeUntil = ms + 15000;
  // Fast while a finger is down or something breathes; slow at rest.
  const bool busy = in.touchDown || in.aDown || ui.hold > 0 || ui.completedAt || faceMoving(ui, ms) ||
                    (ui.refreshAt && ms - ui.refreshAt < 1600) || snap.reviewN;
  const uint32_t frameMs = busy ? 33 : 250;
  if (ms - lastFrame < frameMs) { delay(4); return; }
  lastFrame = ms;

  applyBrightness((int32_t)(wakeUntil - ms) > 0 ? BRIGHT_DAY : brightnessFor(time(nullptr)));
  faceDraw(snap, ui, ms);
  gfx->flush();
}
