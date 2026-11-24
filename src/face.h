// Drawing the orb. Every screen is a function of the snapshot and the UI
// state; nothing here talks to the network.
#pragma once

#include <Arduino.h>

#include "septena.h"

enum Screen : uint8_t { SCREEN_HOME = 0, SCREEN_TASK };

struct UiState {
  Screen screen = SCREEN_HOME;
  int16_t sel = -1;            // index into the snapshot's tasks
  float hold = 0;              // 0..1 hold-to-complete progress
  uint32_t completedAt = 0;    // millis() of the last completion, 0 = none
  uint32_t refreshAt = 0;      // millis() of a refresh asked by a button, 0 = none
};

void faceBegin();
void faceDraw(const Snapshot &s, const UiState &ui, uint32_t ms);

// Touch geometry, in the coordinates the face draws in.
float faceRadius(int16_t x, int16_t y);
bool faceInRing(int16_t x, int16_t y);
bool faceInCenter(int16_t x, int16_t y);
// The segment nearest the touch's angle, or -1 when there are no tasks.
int16_t faceSegmentAt(const Snapshot &s, int16_t x, int16_t y);
