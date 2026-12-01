// Drawing the orb. Every screen is a function of the snapshot and the UI
// state; nothing here talks to the network.
#pragma once
#include "motion.h"

#include <Arduino.h>

#include "septena.h"

// The screens the right button steps through: Today and Review.
enum View : uint8_t { VIEW_TODAY = 0, VIEW_REVIEW, VIEW_COUNT };

struct UiState {
  View view = VIEW_TODAY;
  int16_t sel = -1;            // Today: the open task, -1 = home / active Do
  int16_t reviewSel = 0;       // Review: the item
  int8_t pick = -1;            // Review: the chosen row, -1 = none (a review's default is Accept)
  bool doMenu = false;         // Active Do: tapped center -> Stop for now / Keep going
  uint32_t doPulseAt = 0;      // Planned Do length ended: one calm ripple
  float hold = 0;              // 0..1 hold progress
  uint32_t completedAt = 0;    // millis() of the last completion, 0 = none
  uint32_t refreshAt = 0;      // millis() of a refresh asked by a button, 0 = none
  uint32_t clearedAt = 0;      // millis() the day-cleared burst starts (can be ahead), 0 = none
  // A task completed on another device: its slot pulses and the middle names
  // it for a moment, the app's ghost check. ghostAt 0 = none.
  char ghostIds[6][16] = {};
  uint8_t ghostN = 0;
  char ghostTitle[112] = "";
  uint32_t ghostAt = 0;
  // A task let go on another device (manual cancel or sweep): named for a moment.
  char letGoTitle[112] = "";
  uint8_t letGoN = 0;
  uint32_t letGoAt = 0;
  // A task created on another device or by an agent: named for a moment.
  char addTitle[112] = "";
  char addWho[28] = "";        // the agent, empty = you
  uint8_t addN = 0;
  uint32_t addAt = 0;
  // A hand-off that just arrived: a card over the ring. cardAt 0 = none.
  char cardId[16] = "";
  uint8_t cardN = 0;
  uint32_t cardAt = 0;
  uint32_t cardDoneAt = 0;     // accepted from the card
  // Slots that are opening (a task came onto Today) or filling (done).
  char growIds[6][16] = {};
  uint8_t growN = 0;
  uint32_t growAt = 0;
  char fillIds[6][16] = {};
  uint8_t fillN = 0;
  uint32_t fillAt = 0;
  // Ambient whisper: periodic silent cross-fade surfacing one actionable open
  // task on an idle daytime Today face (no radial wave, no ring dimming).
  char whisperId[16] = "";
  uint32_t whisperAt = 0;
  // 3-beat witness choreography: preserve pre-event count through Beat 1/2, step on exit.
  int16_t prevOpenCount = -1;
  int16_t prevTotalCount = -1;
  bool holdOldCount = false;
  uint32_t countStepAt = 0;
  char pinId[16] = "";
  int16_t pinIdx = -1;
  char spotlightId[16] = "";
};

void faceBegin();
void faceDraw(const Snapshot &s, const UiState &ui, uint32_t ms);

// Touch geometry, in the coordinates the face draws in.
float faceRadius(int16_t x, int16_t y);
bool faceInRing(int16_t x, int16_t y);
bool faceInReviewRim(int16_t x, int16_t y);
bool faceInCenter(int16_t x, int16_t y);
// The segment of an n-segment ring nearest the touch's angle, or -1.
int16_t faceSegmentAt(uint8_t n, int16_t x, int16_t y);
// The choice row of a waiting item under the touch, or -1.
int8_t faceChoiceAt(const ReviewItem &r, int16_t x, int16_t y);
uint8_t faceChoiceCount(const ReviewItem &r);
// The choice row on the active Do menu (0 = Stop for now, 1 = Keep going), or -1.
int8_t faceDoMenuAt(int16_t x, int16_t y);
// Beat 1: ring fill + stamp + spotlight while keeping the old home count.
static const uint32_t WITNESS_LEAD_MS = 420;
// Beat 3: home count step transition after the witness moment exits.
static const uint32_t COUNT_STEP_MS = 380;
// How long a witness moment shows on the orb: Beat 1 lead + 1.5x the app's
// settle window (4.5 s = MOTION_SETTLE_DELAY_MS * 3 / 2).
static const uint32_t GHOST_MS = WITNESS_LEAD_MS + (MOTION_SETTLE_DELAY_MS * 3) / 2;
// How long the stamp ring plays on a slot that just filled.
static const uint32_t STAMP_MS = MOTION_PULSE_RING_MS + 160;
static const uint32_t WHISPER_SHOW_MS = 25000;   // calm 25 s dwell
static const uint32_t WHISPER_FADE_MS = 700;     // slow dip-to-black cross-fade
bool faceGhosting(const UiState &ui, uint32_t ms);
bool faceLettingGo(const UiState &ui, uint32_t ms);
bool faceAdding(const UiState &ui, uint32_t ms);
bool faceWhispering(const UiState &ui, uint32_t ms);
int16_t faceWhisperIndex(const Snapshot &s, const UiState &ui);
// True while a card is up.
static inline bool faceCard(const UiState &ui) { return ui.cardAt != 0; }
// True while anything on screen is moving.
bool faceMoving(const UiState &ui, uint32_t ms);
// True while the day-cleared burst plays or waits to start (clearedAt ahead).
bool faceCelebrating(const UiState &ui, uint32_t ms);
