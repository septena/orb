// Anti-aliased text straight into the PSRAM framebuffer.
#pragma once

#include <Arduino.h>

#include "aafont.h"

extern const AaFont inter_big;     // 104px bold, digits only (32..63)
extern const AaFont inter_clock;   // 46px, digits and ":" only (32..63)
extern const AaFont inter_code;    // 46px, the sign-in code
extern const AaFont inter_title;   // 30px, task titles
extern const AaFont inter_body;    // 19px, body text
extern const AaFont inter_small;   // 14px, labels (uppercase + tracking)

uint16_t blend565(uint16_t bg, uint16_t fg, uint8_t a);

int16_t txtWidth(const AaFont &f, const char *s, int16_t n = -1, int8_t tracking = 0);
void txtDraw(const AaFont &f, const char *s, int16_t x, int16_t baseline,
             uint16_t col, int16_t n = -1, int8_t tracking = 0);
void txtCenter(const AaFont &f, const char *s, int16_t cx, int16_t baseline,
               uint16_t col, int8_t tracking = 0);
void txtRight(const AaFont &f, const char *s, int16_t rightX, int16_t baseline,
              uint16_t col, int8_t tracking = 0);

// How wide a line at this baseline may be, and where it starts. A round
// face answers with the chord; a rectangle with a constant.
typedef int16_t (*TxtWidthFn)(int16_t baseline, int16_t *xLeft);

// Longest prefix of s (breaking at spaces) that fits in maxW. Returns the
// length; *next is where the following line starts.
uint16_t txtFitLine(const AaFont &f, const char *s, int16_t maxW, const char **next);

// Wrap and draw one paragraph at a fixed width. Returns the next baseline.
int16_t txtWrapped(const AaFont &f, const char *s, int16_t x, int16_t baseline,
                   int16_t maxW, int16_t lineH, uint16_t col,
                   uint8_t maxLines, bool center = false);
// Same, with the width asked per line. Lines are centered in that width.
int16_t txtWrappedFn(const AaFont &f, const char *s, TxtWidthFn widthAt,
                     int16_t baseline, int16_t lineH, uint16_t col,
                     uint8_t maxLines);
