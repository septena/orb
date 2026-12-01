// tinyseptena: Septena on the Waveshare ESP32-S3-Touch-AMOLED-1.75 round board.
//
// Two screens: Today and Review. (The Inbox is the band at the top of Today,
// not a place of its own.)
//
//   Today   the ring of today's tasks, or the active server-synced Do (#18).
//           Touch the ring to open the task under the finger (slide to move);
//           tap the middle to go back, double-tap to start a Do, hold to
//           complete it. During a Do, hold to finish or tap for Stop for now /
//           Keep going.
//   Review  what agents ask and hand back. Use the full screen; touch the outer
//           rim (or press PWR) to step through items; tap a row to choose, hold
//           to confirm.
//
// Buttons:
//   PWR press (left)    step through Today tasks or Review items one by one.
//   BOOT press (right)  back to Today home if an item/menu is open; otherwise
//                       switch between Today and Review.
//   BOOT hold (right)   the same as holding the middle (complete, accept);
//                       on a screen with nothing to act on, 5 s opens Wi-Fi setup.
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

static bool touchUsed = false;
static bool holdArmed = false;
static bool scrubbing = false;
static bool scrubMoved = false;
static int16_t scrubStartSel = -1;
static uint32_t lastTouchMs = 0;
static const uint32_t DOUBLE_TAP_MS = 280;
static uint32_t pendingBackAt = 0;
static int16_t pendingBackSel = -1;
static const uint32_t TASK_IDLE_MS = 20000;
static const uint32_t SETUP_HOLD_MS = 5000;
static const uint32_t WHISPER_FIRST_MS = 120000;      // first ambient whisper 2 min after boot
static const uint32_t WHISPER_EVERY_MS = 600000;      // then every 10 min while idle during daytime
static const uint32_t WHISPER_TOUCH_QUIET_MS = 60000; // stay quiet 60 s after any user touch
static uint32_t whisperNextAt = 0;
static char lastWhisperId[16] = "";
static uint32_t bootSince = 0;
static bool bootUsed = false;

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
  const uint8_t fromH = snap.quietFromH;
  const uint8_t toH = snap.quietToH;
  const bool night = fromH > toH
                         ? (t.tm_hour >= fromH || t.tm_hour < toH)
                         : (t.tm_hour >= fromH && t.tm_hour < toH);
  return night ? BRIGHT_NIGHT : BRIGHT_DAY;
}

// ---------------- The current screen's list ----------------

static uint8_t ringCount() {
  switch (ui.view) {
    case VIEW_REVIEW: return snap.reviewN;
    default: return snap.count;
  }
}

static int16_t &selection() {
  switch (ui.view) {
    case VIEW_REVIEW: return ui.reviewSel;
    default: return ui.sel;
  }
}

// Whether a hold acts on the active Do (not on a specific ring task).
static bool holdingActiveDo() {
  return !faceCard(ui) && ui.view == VIEW_TODAY && ui.sel < 0 && snap.doing.active && !ui.doMenu;
}

// The task a hold acts on, or nullptr.
static const OrbTask *holdTarget() {
  if (faceCard(ui)) {
    for (uint8_t i = 0; i < snap.reviewN; i++)
      if (strcmp(snap.review[i].t.id, ui.cardId) == 0)
        return snap.review[i].question ? nullptr : &snap.review[i].t;
    return nullptr;
  }
  switch (ui.view) {
    case VIEW_REVIEW:
      if (ui.reviewSel < 0 || ui.reviewSel >= snap.reviewN) return nullptr;
      if (snap.review[ui.reviewSel].question && ui.pick < 0) return nullptr;
      return &snap.review[ui.reviewSel].t;
    case VIEW_TODAY:
      return ui.sel >= 0 && ui.sel < snap.count ? &snap.tasks[ui.sel] : nullptr;
    default:
      return nullptr;
  }
}

static bool canHoldNow() {
  if (holdingActiveDo()) return true;
  const OrbTask *t = holdTarget();
  return t && !t->done;
}

// Tasks this orb completed itself, so their echo is not mistaken for
// another device's completion.
static char localDone[8][16];
static uint8_t localDoneAt = 0;

static bool isLocalDone(const char *id) {
  for (uint8_t i = 0; i < 8; i++) if (strcmp(localDone[i], id) == 0) return true;
  return false;
}

// Arrivals waiting until the Today ring is idle.
static uint8_t reviewWaiting = 0;
static uint32_t letGoWaiting = 0;
static uint32_t addedWaiting = 0;
static const uint32_t CARD_MS = 8000;
static const uint32_t CARD_GUARD_MS = 1000;
static const uint32_t CARD_DONE_MS = 1200;
static const uint32_t IDLE_MS = 1500;
// The hold-complete moment on a task this orb finished. The day-cleared
// burst waits for it and for the stamp (STAMP_MS, face.h).
static const uint32_t COMPLETED_MS = 900;
static const uint32_t EVENT_STALE_MS = 5 * 60 * 1000;

static int16_t cardIndex() {
  for (uint8_t i = 0; i < snap.reviewN; i++) if (strcmp(snap.review[i].t.id, ui.cardId) == 0) return i;
  return -1;
}

static void endCard() {
  ui.cardAt = 0;
  ui.cardDoneAt = 0;
  ui.hold = 0;
}

static void endWhisper() {
  ui.whisperAt = 0;
  ui.whisperId[0] = 0;
}

static void holdDone(uint32_t ms) {
  if (holdingActiveDo()) {
    strlcpy(localDone[localDoneAt++ % 8], snap.doing.taskId, 16);
    Serial.printf("hold: finish Do %s\n", snap.doing.title);
    netComplete(snap.doing.taskId);
    ui.hold = 0;
    ui.completedAt = ms;
    return;
  }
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
  else if (ui.view == VIEW_TODAY) {
    uint8_t openNow = 0;
    for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) openNow++;
    const uint16_t srvTotal = (uint16_t)snap.openTotal + (uint16_t)snap.doneTodayCount;
    const bool capped = snap.doneKnown && srvTotal > snap.count && snap.count >= MAX_TASKS;
    ui.prevOpenCount = (int16_t)(capped ? snap.openTotal : openNow);
    ui.prevTotalCount = (int16_t)(capped ? srvTotal : snap.count);
    ui.holdOldCount = true;
    ui.countStepAt = 0;
    ui.completedAt = ms ? ms : 1;
  }
}

static void clearWitnessChoreography() {
  ui.holdOldCount = false;
  ui.prevOpenCount = -1;
  ui.prevTotalCount = -1;
  ui.countStepAt = 0;
  ui.pinId[0] = 0;
  ui.pinIdx = -1;
  ui.spotlightId[0] = 0;
}

static void goToday() {
  endCard();
  endWhisper();
  clearWitnessChoreography();
  ui.view = VIEW_TODAY;
  ui.sel = -1;
  ui.doMenu = false;
  ui.hold = 0;
  holdArmed = false;
  pendingBackAt = 0;
  pendingBackSel = -1;
}

static void select(int16_t i) {
  if (i < 0 || i >= ringCount()) return;
  clearWitnessChoreography();
  if (selection() != i) ui.pick = -1;
  selection() = i;
  ui.doMenu = false;
  ui.hold = 0;
  holdArmed = false;
  pendingBackAt = 0;
  pendingBackSel = -1;
}

static int16_t firstOpen() {
  for (uint8_t i = 0; i < snap.count; i++) if (!snap.tasks[i].done) return i;
  return snap.count ? 0 : -1;
}

static void reviewKey(char *out, size_t cap) {
  out[0] = 0;
  if (ui.reviewSel < 0 || ui.reviewSel >= snap.reviewN) return;
  strlcpy(out, snap.review[ui.reviewSel].eventKey, cap);
}

static int16_t pendingOldOpen = -1, pendingOldTotal = -1;
static char pendingAddId[16] = "";

static void takeSnapshot() {
  char keyBefore[64];
  reviewKey(keyBefore, sizeof(keyBefore));
  char today[16] = "", review[16] = "";
  if (ui.sel >= 0 && ui.sel < snap.count) strlcpy(today, snap.tasks[ui.sel].id, 16);
  if (ui.reviewSel >= 0 && ui.reviewSel < snap.reviewN) strlcpy(review, snap.review[ui.reviewSel].t.id, 16);
  static uint8_t lastOpen = 0xFF;
  static char celebratedDay[11] = "";
  static char prevIds[MAX_TASKS][16];
  static bool prevDone[MAX_TASKS];
  static uint8_t prevN = 0;
  char prevDay[11];
  const bool hadToday = snap.fetchedMs != 0;
  strlcpy(prevDay, snap.today, sizeof(prevDay));
  prevN = 0;
  uint8_t prevOpenLocal = 0;
  if (hadToday)
    for (uint8_t i = 0; i < snap.count; i++, prevN++) {
      strlcpy(prevIds[prevN], snap.tasks[i].id, 16);
      prevDone[prevN] = snap.tasks[i].done;
      if (!snap.tasks[i].done) prevOpenLocal++;
    }
  const uint16_t prevServerTotal = (uint16_t)snap.openTotal + (uint16_t)snap.doneTodayCount;
  const bool prevCapped = snap.doneKnown && prevServerTotal > prevN && prevN >= MAX_TASKS;
  const int16_t oldOpen = hadToday ? (int16_t)(prevCapped ? snap.openTotal : prevOpenLocal) : -1;
  const int16_t oldTotal = hadToday ? (int16_t)(prevCapped ? prevServerTotal : prevN) : -1;

  if (!netSnapshot(&snap, snapSeq)) return;
  snapSeq = snap.seq;

  if (!snap.doing.active) ui.doMenu = false;

  const uint32_t now = millis() ? millis() : 1;
  uint8_t ghosts = 0, fills = 0, grows = 0;
  int16_t firstPinIdx = -1;
  char firstGhostId[16] = "";
  if (hadToday && strcmp(prevDay, snap.today) == 0)
    for (uint8_t i = 0; i < snap.count; i++) {
      const OrbTask &t = snap.tasks[i];
      int16_t was = -1;
      for (uint8_t k = 0; k < prevN; k++) if (strcmp(prevIds[k], t.id) == 0) { was = k; break; }
      if (was < 0) {
        if (!t.done) {
          if (grows < 6) strlcpy(ui.growIds[grows++], t.id, 16);
          continue;
        }
      } else if (!t.done) {
        if (prevDone[was]) {
          for (uint8_t k = 0; k < 8; k++) if (strcmp(localDone[k], t.id) == 0) localDone[k][0] = 0;
        }
        continue;
      } else if (prevDone[was]) {
        continue;
      }
      if (fills < 6) strlcpy(ui.fillIds[fills++], t.id, 16);
      if (isLocalDone(t.id)) continue;
      if (!ghosts) {
        strlcpy(ui.ghostTitle, t.title, sizeof(ui.ghostTitle));
        strlcpy(firstGhostId, t.id, sizeof(firstGhostId));
        firstPinIdx = was;
      }
      if (ghosts < 6) strlcpy(ui.ghostIds[ghosts++], t.id, 16);
    }
  // During a Do, nothing that is added, let go, or done shows a card (DO_SPEC §7.1).
  if (!snap.doing.active) {
    if (fills) { ui.fillN = fills; ui.fillAt = now; }
    if (grows) { ui.growN = grows; ui.growAt = now; }
    if (ghosts) {
      ui.ghostN = ghosts;
      ui.ghostAt = now;
      if (oldOpen >= 0 && !ui.holdOldCount && ui.view == VIEW_TODAY && ui.sel < 0) {
        ui.prevOpenCount = oldOpen;
        ui.prevTotalCount = oldTotal;
        ui.holdOldCount = true;
        ui.countStepAt = 0;
      }
      if (firstPinIdx >= 0) {
        strlcpy(ui.pinId, firstGhostId, sizeof(ui.pinId));
        ui.pinIdx = firstPinIdx;
      } else {
        ui.pinId[0] = 0;
        ui.pinIdx = -1;
      }
      strlcpy(ui.spotlightId, firstGhostId, sizeof(ui.spotlightId));
      Serial.printf("done elsewhere: %s%s\n", ui.ghostTitle, ghosts > 1 ? " and more" : "");
    }
  }

  static uint32_t reviewSeen = 0, letGoSeen = 0, addedSeen = 0;
  if (snap.reviewNew.seq != reviewSeen) {
    reviewSeen = snap.reviewNew.seq;
    if (!snap.doing.active) reviewWaiting = snap.reviewNew.n;
  }
  if (snap.letGoNew.seq != letGoSeen) {
    letGoSeen = snap.letGoNew.seq;
    if (!snap.doing.active) {
      letGoWaiting = now;
      if (oldOpen >= 0) { pendingOldOpen = oldOpen; pendingOldTotal = oldTotal; }
    }
  }
  if (snap.addedNew.seq != addedSeen) {
    addedSeen = snap.addedNew.seq;
    if (!snap.doing.active) {
      addedWaiting = now;
      if (oldOpen >= 0) { pendingOldOpen = oldOpen; pendingOldTotal = oldTotal; }
      if (grows) strlcpy(pendingAddId, ui.growIds[0], sizeof(pendingAddId));
      else pendingAddId[0] = 0;
    }
  }

  // Day-cleared burst: plays once per day when the last open Today task
  // finishes, on a day with at least motion.cleared.minDoneToday done. It
  // starts after the moment of that same completion: the DONE witness card
  // (done elsewhere), or the hold-complete and stamp (done here).
  if (snap.fetchedMs) {
    uint8_t open = 0, done = 0;
    for (uint8_t i = 0; i < snap.count; i++) {
      if (snap.tasks[i].done) done++;
      else open++;
    }
    const uint16_t doneToday = snap.doneKnown && snap.doneTodayCount > done ? snap.doneTodayCount : done;
    if (lastOpen != 0xFF && lastOpen > 0 && open == 0 && snap.count > 0 &&
        doneToday >= MOTION_CLEARED_MIN_DONE_TODAY && strcmp(celebratedDay, snap.today) != 0) {
      strlcpy(celebratedDay, snap.today, sizeof(celebratedDay));
      goToday();
      uint32_t at = now;
      auto after = [&at](uint32_t start, uint32_t len) {
        if (start && (int32_t)(start + len - at) > 0) at = start + len;
      };
      if (faceGhosting(ui, now)) after(ui.ghostAt, GHOST_MS);
      after(ui.completedAt, COMPLETED_MS);
      after(ui.fillAt, STAMP_MS);
      ui.clearedAt = at ? at : 1;
      Serial.printf("today cleared (%u done), burst in %lu ms\n", doneToday, (unsigned long)(at - now));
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

// #18: One calm pulse when a planned Do length ends (never at night).
static void checkDoPlannedEnd(uint32_t ms, bool night) {
  static char pulsedSession[40] = "";
  if (!snap.doing.active || snap.doing.plannedMinutes == 0 || snap.doing.startedEpoch <= 0) return;
  if (strcmp(pulsedSession, snap.doing.sessionId) == 0) return;
  const int64_t nowEpoch = (int64_t)time(nullptr) + snap.doing.clockSkewSec;
  const int64_t endEpoch = snap.doing.startedEpoch + (int64_t)snap.doing.plannedMinutes * 60LL;
  if (nowEpoch >= endEpoch) {
    strlcpy(pulsedSession, snap.doing.sessionId, sizeof(pulsedSession));
    if (!night) ui.doPulseAt = ms ? ms : 1;
  }
}

// Shows what arrived, one thing at a time, only on an idle Today ring, never
// during a Do, and never at night. Priority: review/question → done → let go → added.
static void showArrivals(uint32_t ms, bool touching, bool night) {
  if (faceCard(ui)) {
    const int16_t i = cardIndex();
    const bool over = snap.doing.active ||
                      (ui.cardDoneAt ? ms - ui.cardDoneAt > CARD_DONE_MS
                                     : ms - ui.cardAt > CARD_MS && !touching && ui.hold <= 0);
    if (i < 0 || over) endCard();
    return;
  }
  if (night || snap.doing.active) {
    reviewWaiting = 0;
    letGoWaiting = 0;
    addedWaiting = 0;
    return;
  }
  if (letGoWaiting && ms - letGoWaiting > EVENT_STALE_MS) letGoWaiting = 0;
  if (addedWaiting && ms - addedWaiting > EVENT_STALE_MS) addedWaiting = 0;
  const bool homeIdle = (snap.state == NET_READY || snap.state == NET_OFFLINE) && ui.view == VIEW_TODAY &&
                        ui.sel < 0 && !touching &&
                        !faceGhosting(ui, ms) && !faceLettingGo(ui, ms) && !faceAdding(ui, ms) &&
                        !faceCelebrating(ui, ms);
  if (!homeIdle) return;

  if (reviewWaiting && ms - lastTouchMs > IDLE_MS) {
    strlcpy(ui.cardId, snap.reviewNew.id, sizeof(ui.cardId));
    ui.cardN = reviewWaiting;
    reviewWaiting = 0;
    const int16_t i = cardIndex();
    if (i < 0 || snap.review[i].t.done) return;
    ui.cardAt = ms ? ms : 1;
    ui.cardDoneAt = 0;
    ui.hold = 0;
    Serial.printf("card: %s\n", snap.review[i].t.title);
  } else if (letGoWaiting) {
    letGoWaiting = 0;
    strlcpy(ui.letGoTitle, snap.letGoNew.title, sizeof(ui.letGoTitle));
    ui.letGoN = snap.letGoNew.n;
    ui.letGoAt = ms ? ms : 1;
    if (!ui.holdOldCount && pendingOldOpen >= 0) {
      ui.prevOpenCount = pendingOldOpen;
      ui.prevTotalCount = pendingOldTotal;
      ui.holdOldCount = true;
      ui.countStepAt = 0;
    }
    pendingOldOpen = -1;
    pendingOldTotal = -1;
    pendingAddId[0] = 0;
    ui.pinId[0] = 0;
    ui.pinIdx = -1;
    ui.spotlightId[0] = 0;
    Serial.printf("let go: %s (%u)\n", ui.letGoTitle, ui.letGoN);
  } else if (addedWaiting) {
    addedWaiting = 0;
    strlcpy(ui.addTitle, snap.addedNew.title, sizeof(ui.addTitle));
    strlcpy(ui.addWho, snap.addedNew.who, sizeof(ui.addWho));
    ui.addN = snap.addedNew.n;
    ui.addAt = ms ? ms : 1;
    if (!ui.holdOldCount && pendingOldOpen >= 0) {
      ui.prevOpenCount = pendingOldOpen;
      ui.prevTotalCount = pendingOldTotal;
      ui.holdOldCount = true;
      ui.countStepAt = 0;
    }
    if (pendingAddId[0]) strlcpy(ui.spotlightId, pendingAddId, sizeof(ui.spotlightId));
    else ui.spotlightId[0] = 0;
    pendingOldOpen = -1;
    pendingOldTotal = -1;
    pendingAddId[0] = 0;
    ui.pinId[0] = 0;
    ui.pinIdx = -1;
  }
}

static bool isEveningNow() {
  const time_t now = time(nullptr);
  if (now < 1700000000) return false;
  struct tm t;
  localtime_r(&now, &t);
  const int curMin = t.tm_hour * 60 + t.tm_min;
  const int revMin = snap.dailyReviewH * 60 + snap.dailyReviewM;
  const int quietMin = snap.quietFromH * 60;
  return curMin >= revMin && curMin < quietMin;
}

static uint8_t whisperTier(const OrbTask &t) {
  if (t.starred) return 0;
  if (t.dueState == DUE_PAST) return 1;
  if (t.dueState == DUE_TODAY) return 2;
  if (t.workedOnToday) return 3;
  return 4;
}

// Curated round-robin over actionable open Today tasks: starred -> overdue ->
// due today -> worked on today -> remaining open Today. Skips Waiting on.
static bool pickNextWhisperId(char *out, size_t cap) {
  uint8_t order[MAX_TASKS];
  uint8_t n = 0;
  for (uint8_t tier = 0; tier <= 4; tier++) {
    for (uint8_t i = 0; i < snap.count; i++) {
      const OrbTask &t = snap.tasks[i];
      if (t.done || t.review || t.waitingOn[0]) continue;
      if (whisperTier(t) == tier) order[n++] = i;
    }
  }
  if (!n) return false;
  uint8_t pick = 0;
  if (lastWhisperId[0]) {
    for (uint8_t k = 0; k < n; k++) {
      if (strcmp(snap.tasks[order[k]].id, lastWhisperId) == 0) {
        pick = (uint8_t)((k + 1) % n);
        break;
      }
    }
  }
  strlcpy(out, snap.tasks[order[pick]].id, cap);
  return true;
}

static void updateWhisper(uint32_t ms, bool touching, bool night) {
  const bool blocked = night || isEveningNow() || snap.doing.active ||
                       (snap.state != NET_READY && snap.state != NET_OFFLINE) ||
                       !snap.fetchedMs || ui.view != VIEW_TODAY || ui.sel >= 0 ||
                       faceCard(ui) || faceGhosting(ui, ms) || faceLettingGo(ui, ms) ||
                       faceAdding(ui, ms) || faceCelebrating(ui, ms);
  if (ui.whisperAt) {
    if (blocked || !faceWhispering(ui, ms) || faceWhisperIndex(snap, ui) < 0) {
      endWhisper();
      whisperNextAt = ms + WHISPER_EVERY_MS;
    }
    return;
  }
  if (blocked || touching) return;
  if (lastTouchMs && ms - lastTouchMs < WHISPER_TOUCH_QUIET_MS) return;
  if (!whisperNextAt) {
    whisperNextAt = ms + WHISPER_FIRST_MS;
    return;
  }
  if ((int32_t)(ms - whisperNextAt) < 0) return;
  char nextId[16] = "";
  if (!pickNextWhisperId(nextId, sizeof(nextId))) {
    whisperNextAt = ms + WHISPER_EVERY_MS;
    return;
  }
  strlcpy(ui.whisperId, nextId, sizeof(ui.whisperId));
  strlcpy(lastWhisperId, nextId, sizeof(lastWhisperId));
  ui.whisperAt = ms ? ms : 1;
  whisperNextAt = ms + WHISPER_SHOW_MS + WHISPER_EVERY_MS;
}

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
    pendingBackAt = 0;
    pendingBackSel = -1;
    bootSince = ms ? ms : 1;
    bootUsed = faceCard(ui) && ms - ui.cardAt < CARD_GUARD_MS;
  }
  const uint32_t held = bootSince ? ms - bootSince : 0;
  const bool ready = snap.state == NET_READY || snap.state == NET_OFFLINE;
  const bool canHold = ready && canHoldNow();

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
  if (bootSince) {
    bootSince = 0;
    ui.hold = 0;
    if (!bootUsed && held < 600 && ready && faceCard(ui)) {
      openCard();
    } else if (!bootUsed && held < 600 && ready) {
      if (ui.view == VIEW_TODAY && (ui.sel >= 0 || ui.doMenu)) {
        goToday();
      } else if (ui.view == VIEW_TODAY) {
        endWhisper();
        ui.view = VIEW_REVIEW;
        ui.pick = -1;
        ui.doMenu = false;
        Serial.println("view: review");
        netRefreshNow();
      } else {
        goToday();
        Serial.println("view: today");
      }
    }
    return true;
  }
  if (in.bPressed) {
    pendingBackAt = 0;
    pendingBackSel = -1;
    if (ready) {
      endCard();
      endWhisper();
      ui.doMenu = false;
      if (ui.view == VIEW_TODAY && snap.count > 0) {
        const uint8_t start = ui.sel < 0 ? 0 : (uint8_t)((ui.sel + 1) % snap.count);
        for (uint8_t step = 0; step < snap.count; step++) {
          const uint8_t idx = (uint8_t)((start + step) % snap.count);
          if (!snap.tasks[idx].done) { select(idx); break; }
        }
      } else if (ui.view == VIEW_REVIEW && snap.reviewN > 0) {
        const uint8_t start = (uint8_t)((ui.reviewSel + 1) % snap.reviewN);
        for (uint8_t step = 0; step < snap.reviewN; step++) {
          const uint8_t idx = (uint8_t)((start + step) % snap.reviewN);
          if (!snap.review[idx].t.done) { select(idx); break; }
        }
      }
    }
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

  if (in.touchBegan && faceCard(ui) && ms - ui.cardAt < CARD_GUARD_MS) {
    touchUsed = true;
    return;
  }

  const uint8_t n = ringCount();
  int16_t &sel = selection();
  const int8_t reviewRow = (ui.view == VIEW_REVIEW && n && !snap.review[ui.reviewSel].t.done)
                               ? faceChoiceAt(snap.review[ui.reviewSel], in.x, in.y)
                               : -1;
  const bool inRim = (ui.view == VIEW_REVIEW) ? (n > 1 && reviewRow < 0 && faceInReviewRim(in.x, in.y))
                                              : (faceInRing(in.x, in.y) && n);

  if (in.touchBegan && inRim) {
    endCard();
    endWhisper();
    ui.doMenu = false;
    pendingBackAt = 0;
    pendingBackSel = -1;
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
      if (ui.view == VIEW_TODAY && !scrubMoved && scrubStartSel >= 0 && scrubStartSel == ui.sel) ui.sel = -1;
    }
    return;
  }

  if (in.touchBegan && reviewRow >= 0) ui.pick = reviewRow;

  if (in.touchBegan) {
    const bool inHoldZone = (ui.view == VIEW_REVIEW) ? (reviewRow >= 0 || !faceInReviewRim(in.x, in.y))
                                                     : faceInCenter(in.x, in.y);
    holdArmed = inHoldZone && canHoldNow();
  }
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
    } else if (ui.view == VIEW_TODAY && ui.sel < 0 && snap.doing.active && ui.doMenu) {
      if (in.tap) {
        const int8_t choice = faceDoMenuAt(in.x, in.y);
        if (choice == 0) {
          Serial.printf("tap: stop Do %s\n", snap.doing.title);
          netStopDo(snap.doing.sessionId);
          ui.doMenu = false;
        } else {
          ui.doMenu = false;
        }
      }
    } else if ((in.swipeLeft || in.swipeRight) && n && (ui.view != VIEW_TODAY || ui.sel >= 0)) {
      select((int16_t)((sel + (in.swipeLeft ? 1 : n - 1)) % n));
    } else if (in.tap && faceInCenter(in.x, in.y) && ui.view == VIEW_TODAY) {
      if (ui.sel < 0) {
        if (snap.doing.active) {
          ui.doMenu = true;
        } else if (faceWhispering(ui, ms) && ms - ui.whisperAt >= CARD_GUARD_MS) {
          const int16_t wi = faceWhisperIndex(snap, ui);
          endWhisper();
          select(wi >= 0 ? wi : firstOpen());
        } else {
          endWhisper();
          select(firstOpen());
        }
      } else if (!snap.tasks[ui.sel].done && !snap.tasks[ui.sel].review) {
        if (pendingBackAt && pendingBackSel == ui.sel && (ms - pendingBackAt) <= DOUBLE_TAP_MS) {
          // Double-tap the middle of an open task starts a server-synced Do.
          pendingBackAt = 0;
          pendingBackSel = -1;
          Serial.printf("double-tap: start Do %s\n", snap.tasks[ui.sel].title);
          netStartDo(snap.tasks[ui.sel].id);
          goToday();
        } else {
          pendingBackAt = ms ? ms : 1;
          pendingBackSel = ui.sel;
        }
      } else {
        pendingBackAt = 0;
        pendingBackSel = -1;
        goToday();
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
  // Drop legacy NVS pin on upgrade (DO_SPEC §7.1: a stored pin does not start a Do).
  {
    Preferences p;
    p.begin("orb", false);
    p.remove("pin");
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
  if (pendingBackAt) {
    if (ui.view != VIEW_TODAY || ui.sel != pendingBackSel || ui.hold > 0 || scrubbing) {
      pendingBackAt = 0;
      pendingBackSel = -1;
    } else if (!in.touchDown && (ms - pendingBackAt) > DOUBLE_TAP_MS) {
      pendingBackAt = 0;
      pendingBackSel = -1;
      goToday();
    }
  }

  if (in.touchDown || in.touchBegan || in.aDown || in.bPressed) lastTouchMs = ms;
  // Left alone, every screen drifts back to Today (or active Do).
  if ((ui.view != VIEW_TODAY || ui.sel >= 0 || ui.doMenu) && !in.touchDown && !in.aDown &&
      ms - lastTouchMs > TASK_IDLE_MS)
    goToday();

  const bool night = brightnessFor(time(nullptr)) == BRIGHT_NIGHT;
  checkDoPlannedEnd(ms, night);
  showArrivals(ms, in.touchDown || in.aDown, night);
  updateWhisper(ms, in.touchDown || in.aDown, night);

  if (ui.completedAt && ms - ui.completedAt > COMPLETED_MS) {
    ui.completedAt = 0;
    ui.sel = -1;
  }

  // Beat 3 hand-off: once witness animation or local completion exits back to Today home,
  // release any pinned slot/spotlight and animate the hero count step.
  const bool witnessing = faceGhosting(ui, ms) || faceLettingGo(ui, ms) || faceAdding(ui, ms);
  if (!witnessing && !ui.completedAt && (ui.holdOldCount || ui.pinId[0] || ui.spotlightId[0])) {
    if (ui.holdOldCount && ui.view == VIEW_TODAY && ui.sel < 0) {
      ui.countStepAt = ms ? ms : 1;
    }
    ui.holdOldCount = false;
    ui.pinId[0] = 0;
    ui.pinIdx = -1;
    ui.spotlightId[0] = 0;
  }
  if (ui.countStepAt && ms - ui.countStepAt >= COUNT_STEP_MS) {
    ui.countStepAt = 0;
    ui.prevOpenCount = -1;
    ui.prevTotalCount = -1;
  }

  static uint32_t lastFrame = 0, wakeUntil = 0;
  static bool wasBusy = false;
  if (in.touchBegan || in.aDown || in.bPressed) wakeUntil = ms + 15000;
  // Fast while a finger is down, booting, or something breathes/animates; slow at rest.
  const bool booting = snap.state == NET_CONNECTING || snap.state == NET_NO_TIME ||
                       (!snap.fetchedMs && snap.state != NET_SETUP && snap.state != NET_PAIRING);
  const bool busy = in.touchDown || in.aDown || pendingBackAt || ui.hold > 0 || ui.completedAt || booting || faceMoving(ui, ms) ||
                    (ui.refreshAt && ms - ui.refreshAt < 1600) || snap.reviewN || snap.workingCount;
  // Render immediately when waking from idle so short spring pops never drop their first frames.
  const bool waking = busy && !wasBusy;
  wasBusy = busy;
  const uint32_t frameMs = waking ? 0 : (busy ? 33 : 250);
  if (ms - lastFrame < frameMs) { delay(4); return; }
  lastFrame = ms;

  applyBrightness((int32_t)(wakeUntil - ms) > 0 ? BRIGHT_DAY : brightnessFor(time(nullptr)));
  faceDraw(snap, ui, ms);
  gfx->flush();
}
