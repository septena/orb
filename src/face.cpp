// Drawing the orb. Every screen is a function of the snapshot and the UI
// state; nothing here talks to the network.
//
// The ring is drawn per pixel from a table built once at boot: every pixel in
// the band around the ring, with its angle and radius. Each frame looks the
// angle up in a segment table and the radius in the bands below, which gives
// anti-aliased edges without a graphics library's arc code.
#include "face.h"

#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include <time.h>

#include "board_display.h"
#include "config.h"
#include "text.h"
#include "tokens.h"

static constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static const uint16_t BLACK = 0;
static const uint16_t INK = rgb(0xF4, 0xF3, 0xEF);
static const uint16_t MUTED = rgb(0x9A, 0x96, 0x8F);
static const uint16_t CHECKBOX = rgb(0x82, 0x7F, 0x7A);   // canonical neutral checkbox gray
static const uint16_t HINT = rgb(0x7A, 0x77, 0x72);       // legible action footer hints
static const uint16_t FAINT = rgb(0x5E, 0x5C, 0x58);
static const uint16_t TRACK = rgb(0x2A, 0x2A, 0x28);
// Semantic colors from septena registry/tokens.json (dark appearance):
static const uint16_t OVERDUE = TOKEN_OVERDUE_RED;
static const uint16_t STARRED = TOKEN_TODAY_ACCENT;

static const int16_t CX = SCR_W / 2, CY = SCR_H / 2;
// Bands, in px from the center.
static const float RING_IN = 179, RING_OUT = 215;       // the task / timer ring (36 px band)
static const float HOLLOW = 2.6f;                       // open-checkbox outline width
static const float DUE_IN = 170.5f, DUE_OUT = 174;      // deadline line, just inside the ring
static const float SEL_IN = 221, SEL_OUT = 226;         // selection mark
static const float MARK_R = (RING_IN + RING_OUT) / 2;
static const float PROG_IN = 150, PROG_OUT = 156;       // hold-to-act progress ring
static const float THIN_IN = 219.5f, THIN_OUT = 224.5f; // outer rim line for full-screen Review / Asks
static const float REV_R = 200.0f;                      // full-screen Review content radius inside the thin rim
static const float BAND_IN = PROG_IN - 2, BAND_OUT = SEL_OUT + 2;

struct RingPx {
  uint32_t idx;    // framebuffer index
  uint16_t ang;    // 0 = top, clockwise, full turn = 65536
  uint16_t r16;    // radius * 16
};
static RingPx *px = nullptr;
static uint32_t pxCount = 0;

static const uint16_t BUCKETS = 2048;   // angle resolution of the segment table
static int8_t segAt[BUCKETS];           // segment per bucket, -1 = gap
static uint32_t segSeq = 0xFFFFFFFF;

static uint16_t angleOf(float dx, float dy) {
  float a = atan2f(dx, -dy);            // 0 at top, clockwise on screen
  if (a < 0) a += 2 * (float)M_PI;
  return (uint16_t)(a / (2 * (float)M_PI) * 65536.0f);
}

void faceBegin() {
  uint32_t n = 0;
  for (int16_t y = 0; y < SCR_H; y++)
    for (int16_t x = 0; x < SCR_W; x++) {
      const float r = hypotf(x + 0.5f - CX, y + 0.5f - CY);
      if (r >= BAND_IN && r <= BAND_OUT) n++;
    }
  px = (RingPx *)heap_caps_malloc(sizeof(RingPx) * n, MALLOC_CAP_SPIRAM);
  if (!px) { Serial.println("face: no PSRAM for the ring table"); return; }
  for (int16_t y = 0; y < SCR_H; y++)
    for (int16_t x = 0; x < SCR_W; x++) {
      const float dx = x + 0.5f - CX, dy = y + 0.5f - CY;
      const float r = hypotf(dx, dy);
      if (r < BAND_IN || r > BAND_OUT) continue;
      px[pxCount++] = {(uint32_t)y * SCR_W + x, angleOf(dx, dy), (uint16_t)(r * 16)};
    }
  Serial.printf("face: ring table %lu px\n", (unsigned long)pxCount);
}

// ---------------- Layout ----------------

static float slotW[MAX_TASKS];
static bool slotBreak[MAX_TASKS];
static uint32_t breakSig = 0;
static bool slotsMoving = false;

static void layout(uint8_t n, float *a0, float *a1) {
  if (!n) return;
  const float gap = n > 32 ? 0.003f : n > 20 ? 0.0045f : 0.007f;
  const float extraGap = n > 26 ? 0.0055f : 0.010f;
  uint8_t breaks = 0;
  for (uint8_t i = 0; i < n; i++) if (slotBreak[i]) breaks++;
  const float extraTotal = fminf(0.14f, breaks * extraGap);
  const float eachExtra = breaks ? extraTotal / breaks : 0.0f;
  const float usable = 1.0f - extraTotal;
  float total = n;
  if (slotsMoving) {
    total = 0;
    for (uint8_t i = 0; i < n; i++) total += slotW[i];
    if (total <= 0) total = 1;
  }
  float at = (slotBreak[0] ? eachExtra * 0.5f : 0.0f);
  for (uint8_t i = 0; i < n; i++) {
    if (i > 0 && slotBreak[i]) at += eachExtra;
    const float w = slotsMoving ? slotW[i] : 1;
    const float turn = (w / total) * usable, g = gap * w;
    a0[i] = at + g * 0.5f;
    a1[i] = at + turn - g * 0.5f;
    at += turn;
  }
}

static void buildSegments(uint8_t n) {
  const uint32_t key = ((uint32_t)n) | (breakSig << 8);
  if (segSeq == key && !slotsMoving) return;
  segSeq = slotsMoving ? 0xFFFFFFFF : key;
  memset(segAt, -1, sizeof(segAt));
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(n, a0, a1);
  for (uint8_t i = 0; i < n; i++) {
    const int32_t b0 = (int32_t)ceilf(a0[i] * BUCKETS), b1 = (int32_t)floorf(a1[i] * BUCKETS);
    for (int32_t b = b0; b <= b1 && b < BUCKETS; b++) if (b >= 0) segAt[b] = (int8_t)i;
  }
}

// ---------------- Touch geometry ----------------

float faceRadius(int16_t x, int16_t y) { return hypotf(x - CX, y - CY); }
bool faceInRing(int16_t x, int16_t y) {
  const float r = faceRadius(x, y);
  return r >= RING_IN - 30 && r <= SCR_W;
}
bool faceInReviewRim(int16_t x, int16_t y) { return faceRadius(x, y) >= THIN_IN - 20.0f; }
bool faceInCenter(int16_t x, int16_t y) { return faceRadius(x, y) < RING_IN - 30; }

int16_t faceSegmentAt(uint8_t n, int16_t x, int16_t y) {
  if (!n) return -1;
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(n, a0, a1);
  const float t = angleOf(x - CX, y - CY) / 65536.0f;
  int16_t best = -1;
  float bestD = 2;
  for (uint8_t i = 0; i < n; i++) {
    float d = fabsf(t - (a0[i] + a1[i]) / 2);
    if (d > 0.5f) d = 1 - d;
    if (d < bestD) { bestD = d; best = i; }
  }
  return best;
}

// ---------------- Drawing primitives ----------------

static float easeInOut(float x) { return x < 0.5f ? 2 * x * x : 1 - powf(-2 * x + 2, 2) / 2; }

static inline uint8_t edgeAlpha(float r, float in, float out) {
  const float a = fminf(r - in, out - r) + 0.5f;
  if (a <= 0) return 0;
  if (a >= 1) return 255;
  return (uint8_t)(a * 255);
}

// Color of one Today checkbox tile (server-decided flags only; no orb-only rules).
// Mirrors TaskCheckbox + registry/tokens.json + registry/rules.json:
// - Done: user's accent filled with crisp checkmark
// - Open: neutral gray outline, smoothly faded down to fadeMinOpacity over fadeWindowDays
static uint16_t segColor(const Snapshot &s, const OrbTask &t) {
  if (t.done) return s.accent;
  if (t.days >= 1) {
    const float fill = fminf(1.0f, (float)t.days / (float)TOKEN_FADE_WINDOW_DAYS);
    const float op = 1.0f - (1.0f - TOKEN_FADE_MIN_OPACITY) * fill;
    return blend565(BLACK, CHECKBOX, (uint8_t)lroundf(op * 255.0f));
  }
  return CHECKBOX;
}

static bool segHollow(const OrbTask &t) { return !t.done; }

static void drawStar(float cx, float cy, float r, uint16_t col) {
  float vx[10], vy[10];
  for (uint8_t i = 0; i < 10; i++) {
    const float a = (float)M_PI * i / 5;
    const float rr = (i & 1) ? r * 0.42f : r;
    vx[i] = cx + sinf(a) * rr;
    vy[i] = cy - cosf(a) * rr;
  }
  uint16_t *fb = gfx->fb();
  for (int16_t y = (int16_t)(cy - r - 1); y <= (int16_t)(cy + r + 1); y++) {
    if (y < 0 || y >= SCR_H) continue;
    for (int16_t x = (int16_t)(cx - r - 1); x <= (int16_t)(cx + r + 1); x++) {
      if (x < 0 || x >= SCR_W) continue;
      uint8_t hits = 0;
      for (uint8_t sy = 0; sy < 4; sy++)
        for (uint8_t sx = 0; sx < 4; sx++) {
          const float px0 = x + (sx + 0.5f) / 4, py0 = y + (sy + 0.5f) / 4;
          bool in = false;
          for (uint8_t i = 0, j = 9; i < 10; j = i++)
            if (((vy[i] > py0) != (vy[j] > py0)) &&
                (px0 < (vx[j] - vx[i]) * (py0 - vy[i]) / (vy[j] - vy[i]) + vx[i]))
              in = !in;
          if (in) hits++;
        }
      if (!hits) continue;
      uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
      dst = blend565(dst, col, hits >= 16 ? 255 : (uint8_t)(hits * 16));
    }
  }
}

struct SegStyle {
  uint16_t color;
  bool hollow;          // empty outline (open); otherwise filled
  bool dashed;          // agent proposal in Inbox: dashed neutral outline
  bool cornerDot;       // open task with agent work or Review hand-off
  bool cornerPulse;     // active agent working: calm slow pulse on corner dot
  uint16_t cornerColor; // corner dot color (s.accent)
  float fill;           // hollow only: completion fill animation progress, 0..1
  uint16_t due;         // deadline tick color, 0 = none
  float dueLen;         // share of the slot's width
  bool checked;         // canonical checkmark glyph inside done checkbox tile
};

static SegStyle styleOf(const Snapshot &s, const OrbTask &t) {
  const bool hasDot = !t.done && !t.proposal && (t.review || t.working);
  const bool dueMark = !t.done && (t.dueState == DUE_PAST || t.dueState == DUE_TODAY);
  SegStyle st = {
      segColor(s, t),
      segHollow(t),
      !t.done && t.proposal,
      hasDot,
      hasDot && t.working && !t.review,
      s.accent,
      0.0f,
      dueMark ? OVERDUE : (uint16_t)0,
      dueMark ? 0.55f : 0.0f,
      t.done,
  };
  return st;
}

static float distSeg(float px0, float py0, float ax, float ay, float bx, float by);

// Canonical crisp checkmark inside a completed ring checkbox tile (mirrors TaskCheckbox.swift).
static uint16_t checkInkFor(uint16_t bg565) {
  for (uint8_t i = 0; i < TOKEN_FRUIT_ACCENT_COUNT; i++) {
    if (TOKEN_FRUIT_ACCENTS[i].dark565 == bg565) return TOKEN_FRUIT_ACCENTS[i].checkDark565;
  }
  const uint32_t r = ((bg565 >> 11) & 0x1F) * 255 / 31;
  const uint32_t g = ((bg565 >> 5) & 0x3F) * 255 / 63;
  const uint32_t b = (bg565 & 0x1F) * 255 / 31;
  const uint32_t lum = (r * 77 + g * 150 + b * 29) >> 8;
  return lum > 185 ? rgb(0x14, 0x15, 0x18) : INK;
}

static void drawSlotCheck(float mx, float my, float sc, uint16_t col) {
  if (sc < 0.35f) return;
  uint16_t *fb = gfx->fb();
  const float ax = mx - 6.0f * sc, ay = my + 0.4f * sc;
  const float bx = mx - 1.5f * sc, by = my + 4.9f * sc;
  const float cx1 = mx + 6.4f * sc, cy1 = my - 4.9f * sc;
  const float halfW = 1.65f * sc;
  const int16_t reach = (int16_t)(9.0f * sc + 3.0f);
  for (int16_t y = (int16_t)my - reach; y <= (int16_t)my + reach; y++) {
    if (y < 0 || y >= SCR_H) continue;
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    for (int16_t x = (int16_t)mx - reach; x <= (int16_t)mx + reach; x++) {
      if (x < 0 || x >= SCR_W) continue;
      const float d1 = distSeg(x + 0.5f, y + 0.5f, ax, ay, bx, by);
      const float d2 = distSeg(x + 0.5f, y + 0.5f, bx, by, cx1, cy1);
      const float d = d1 < d2 ? d1 : d2;
      const float al = fminf(1.0f, fmaxf(0.0f, halfW + 0.55f - d));
      if (al <= 0.0f) continue;
      row[x] = blend565(row[x], col, al >= 1.0f ? 255 : (uint8_t)(al * 255.0f));
    }
  }
}

static void drawRing(const SegStyle *st, uint8_t n, int16_t sel, float progress, uint16_t progCol,
                     uint32_t ms, int16_t highlight = -1, uint8_t hlAlpha = 0) {
  if (!px) return;
  buildSegments(n);
  uint16_t *fb = gfx->fb();
  const int16_t focus = sel >= 0 ? sel : (highlight >= 0 && hlAlpha > 0 ? highlight : -1);
  const uint8_t dimKeep = sel >= 0
                              ? 85
                              : (highlight >= 0 && hlAlpha > 0)
                                    ? (uint8_t)(255 - (uint16_t)hlAlpha * (255 - 85) / 255)
                                    : 255;
  const uint8_t metaDimKeep = sel >= 0
                                  ? 100
                                  : (highlight >= 0 && hlAlpha > 0)
                                        ? (uint8_t)(255 - (uint16_t)hlAlpha * (255 - 100) / 255)
                                        : 255;
  uint16_t colors[MAX_TASKS];
  for (uint8_t i = 0; i < n; i++) {
    uint16_t c = st[i].color;
    if (focus >= 0 && i != focus) c = blend565(BLACK, c, dimKeep);
    colors[i] = c;
  }
  const float cornerPulse = 0.58f + 0.42f * (0.5f + 0.5f * sinf(ms / 1100.0f));
  const uint16_t progAng = (uint16_t)(fminf(progress > 0 ? progress : 0, 0.9999f) * 65536.0f);
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(n, a0, a1);
  const float hollowW = n > 24 ? 2.0f : HOLLOW;
  const float rMid = (RING_IN + RING_OUT) * 0.5f;
  const float hr = (RING_OUT - RING_IN) * 0.5f;
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r >= RING_IN - 1 && r <= RING_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n) continue;
      const float turn = p.ang / 65536.0f;
      const float arc = 2 * (float)M_PI * r;
      const float segMid = (a0[seg] + a1[seg]) * 0.5f;
      const float hs = (a1[seg] - a0[seg]) * 0.5f * arc;
      const float rOff = r - rMid;
      const float sOff = (turn - segMid) * arc;
      const float dr = fabsf(rOff);
      const float ds = fabsf(sOff);
      // Canonical checkbox corner radius: 25% of the shorter box side (0.5 * half-side).
      const float minH = hr < hs ? hr : hs;
      const float cr = fminf(7.5f, minH * 0.5f);
      const float qr = dr - (hr - cr);
      const float qs = ds - (hs - cr);
      const float d = (qr > 0.0f && qs > 0.0f)
                          ? (sqrtf(qr * qr + qs * qs) - cr)
                          : ((qr > qs ? qr : qs) - cr);
      const float outer = fminf(1.0f, fmaxf(0.0f, 0.5f - d));
      if (outer <= 0.0f) continue;
      float al = outer;
      if (st[seg].hollow) {
        const float inner = fminf(1.0f, fmaxf(0.0f, d + hollowW + 0.5f));
        al = outer < inner ? outer : inner;
        if (al > 0.0f && st[seg].dashed && st[seg].fill <= 0.0f) {
          const float sx = hs - cr;
          const float sy = hr - cr;
          const float qtr = 0.5f * (float)M_PI * cr;
          const float perimTotal = 4.0f * (sx + sy) + 2.0f * (float)M_PI * cr;
          float pLen = 0.0f;
          if (rOff >= 0.0f && ds <= sx) {
            pLen = sOff + sx;
          } else if (sOff > sx && rOff > sy) {
            pLen = 2.0f * sx + cr * atan2f(sOff - sx, rOff - sy);
          } else if (sOff >= 0.0f && dr <= sy) {
            pLen = 2.0f * sx + qtr + (sy - rOff);
          } else if (sOff > sx && rOff < -sy) {
            pLen = 2.0f * sx + qtr + 2.0f * sy + cr * atan2f(-sy - rOff, sOff - sx);
          } else if (rOff < 0.0f && ds <= sx) {
            pLen = 2.0f * sx + 2.0f * qtr + 2.0f * sy + (sx - sOff);
          } else if (sOff < -sx && rOff < -sy) {
            pLen = 4.0f * sx + 2.0f * qtr + 2.0f * sy + cr * atan2f(-sx - sOff, -sy - rOff);
          } else if (sOff < 0.0f && dr <= sy) {
            pLen = 4.0f * sx + 3.0f * qtr + 2.0f * sy + (rOff + sy);
          } else {
            pLen = 4.0f * sx + 3.0f * qtr + 4.0f * sy + cr * atan2f(rOff - sy, -sx - sOff);
          }
          const float targetPitch = hollowW * (TOKEN_CHECKBOX_PROPOSAL_DASH + TOKEN_CHECKBOX_PROPOSAL_GAP) * 1.45f;
          int dashN = (int)lroundf(perimTotal / targetPitch);
          if (dashN < 4) dashN = 4;
          const float period = perimTotal / (float)dashN;
          const float dashRatio = TOKEN_CHECKBOX_PROPOSAL_DASH /
                                  (TOKEN_CHECKBOX_PROPOSAL_DASH + TOKEN_CHECKBOX_PROPOSAL_GAP);
          const float dashOn = period * dashRatio;
          const float phase = fmodf(pLen + 0.5f * dashOn, period);
          float dDash = 0.0f;
          if (phase > dashOn) {
            const float dStart = period - phase;
            const float dEnd = phase - dashOn;
            dDash = dStart < dEnd ? dStart : dEnd;
          }
          al *= fminf(1.0f, fmaxf(0.0f, 0.55f - dDash));
        }
        if (st[seg].fill > 0) {
          const float top = RING_IN + st[seg].fill * (RING_OUT - RING_IN);
          const float fillA = fminf(1.0f, fmaxf(0.0f, top - r + 0.5f));
          const float clipped = outer < fillA ? outer : fillA;
          if (clipped > al) al = clipped;
        }
      }
      const uint8_t a = (uint8_t)(al * 255.0f);
      if (a) fb[p.idx] = blend565(fb[p.idx], colors[seg], a);
    } else if (r >= DUE_IN - 1 && r <= DUE_OUT + 1) {
      const float turn = p.ang / 65536.0f;
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n || !st[seg].due) continue;
      const float half = (a1[seg] - a0[seg]) / 2 * st[seg].dueLen;
      const float off = (half - fabsf(turn - (a0[seg] + a1[seg]) / 2)) * 2 * (float)M_PI * r;
      const uint8_t aR = edgeAlpha(r, DUE_IN, DUE_OUT), aA = edgeAlpha(off, 0, 1e6f);
      uint16_t c = st[seg].due;
      if (focus >= 0 && seg != focus) c = blend565(BLACK, c, metaDimKeep);
      const uint8_t a = aR < aA ? aR : aA;
      if (a) fb[p.idx] = blend565(fb[p.idx], c, a);
    } else if (r >= SEL_IN - 1 && r <= SEL_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n) continue;
      if (sel >= 0 && seg == sel) {
        const uint8_t a = edgeAlpha(r, SEL_IN, SEL_OUT);
        if (a) fb[p.idx] = blend565(fb[p.idx], INK, a);
      } else if (sel < 0 && highlight >= 0 && seg == highlight && hlAlpha > 0) {
        const uint8_t a = (uint8_t)((uint16_t)edgeAlpha(r, SEL_IN, SEL_OUT) * hlAlpha / 255);
        if (a) fb[p.idx] = blend565(fb[p.idx], INK, a);
      }
    } else if (progress >= 0 && r >= PROG_IN - 1 && r <= PROG_OUT + 1) {
      const uint8_t a = edgeAlpha(r, PROG_IN, PROG_OUT);
      if (!a) continue;
      const uint16_t c = (progress > 0 && p.ang <= progAng) ? progCol : TRACK;
      fb[p.idx] = blend565(fb[p.idx], c, a);
    }
  }
  const float ringCirc = 2.0f * (float)M_PI * MARK_R;
  for (uint8_t i = 0; i < n; i++) {
    const float t = (a0[i] + a1[i]) / 2 * 2 * (float)M_PI;
    const float stSin = sinf(t), stCos = cosf(t);
    const float mx = CX + stSin * MARK_R, my = CY - stCos * MARK_R;
    const float slotWpx = (a1[i] - a0[i]) * ringCirc;
    if (st[i].checked && !st[i].hollow) {
      if (slotWpx >= 14.0f) {
        const float sc = fminf(1.05f, (slotWpx - 6.0f) / 20.0f);
        uint16_t ink = checkInkFor(st[i].color);
        if (focus >= 0 && i != focus) ink = blend565(BLACK, ink, dimKeep);
        drawSlotCheck(mx, my, sc, ink);
      }
    }
    if (st[i].cornerDot && st[i].hollow) {
      const float rDot = RING_OUT - 1.5f;
      const float tDot = a1[i] * 2.0f * (float)M_PI - 1.5f / rDot;
      const float dx = CX + sinf(tDot) * rDot;
      const float dy = CY - cosf(tDot) * rDot;
      const float dotR = n > 24 ? 3.6f : 4.5f;
      const float haloR = dotR + 2.2f;
      uint16_t dc = st[i].cornerColor;
      if (st[i].cornerPulse) dc = blend565(BLACK, dc, (uint8_t)lroundf(cornerPulse * 255.0f));
      if (focus >= 0 && i != focus) dc = blend565(BLACK, dc, metaDimKeep);
      for (uint8_t pass = 0; pass < 2; pass++) {
        const float rad = pass ? dotR : haloR;
        const uint16_t col = pass ? dc : BLACK;
        const int16_t reach = (int16_t)ceilf(rad + 1.0f);
        for (int16_t y = (int16_t)dy - reach; y <= (int16_t)dy + reach; y++) {
          if (y < 0 || y >= SCR_H) continue;
          for (int16_t x = (int16_t)dx - reach; x <= (int16_t)dx + reach; x++) {
            if (x < 0 || x >= SCR_W) continue;
            const float al = rad + 0.5f - hypotf(x + 0.5f - dx, y + 0.5f - dy);
            if (al <= 0.0f) continue;
            uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
            dst = blend565(dst, col, al >= 1.0f ? 255 : (uint8_t)(al * 255.0f));
          }
        }
      }
    }
  }
}

// #18: Continuous timer ring during an active Do.
static void drawDoRing(const Snapshot &s, float share, float progress, uint32_t ms) {
  if (!px) return;
  const uint16_t fillAng = (uint16_t)(fminf(fmaxf(share, 0.0f), 0.9999f) * 65536.0f);
  const uint16_t progAng = (uint16_t)(fminf(progress > 0 ? progress : 0, 0.9999f) * 65536.0f);
  uint16_t *fb = gfx->fb();
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r >= RING_IN - 1 && r <= RING_OUT + 1) {
      const uint8_t a = edgeAlpha(r, RING_IN, RING_OUT);
      if (!a) continue;
      const bool filled = share >= 0.999f || (share > 0.001f && p.ang <= fillAng);
      fb[p.idx] = blend565(fb[p.idx], filled ? s.accent : TRACK, a);
    } else if (progress >= 0 && r >= PROG_IN - 1 && r <= PROG_OUT + 1) {
      const uint8_t a = edgeAlpha(r, PROG_IN, PROG_OUT);
      if (!a) continue;
      const uint16_t c = (progress > 0 && p.ang <= progAng) ? s.accent : TRACK;
      fb[p.idx] = blend565(fb[p.idx], c, a);
    }
  }
  (void)ms;
}

// Thin outer rim ring for full-screen Review / Asks.
static void drawThinRing(const SegStyle *st, uint8_t n, int16_t sel, float progress, uint16_t progCol, uint32_t ms) {
  if (!px) return;
  uint16_t *fb = gfx->fb();
  const float breath = 0.72f + 0.28f * (0.5f + 0.5f * sinf(ms / 600.0f));
  if (progress > 0.0f) {
    const uint16_t progAng = (uint16_t)(fminf(progress, 0.9999f) * 65536.0f);
    for (uint32_t k = 0; k < pxCount; k++) {
      const RingPx &p = px[k];
      const float r = p.r16 / 16.0f;
      if (r < THIN_IN - 1.0f || r > THIN_OUT + 1.0f) continue;
      const bool lit = p.ang <= progAng;
      const uint8_t a = lit ? edgeAlpha(r, THIN_IN, THIN_OUT) : edgeAlpha(r, 220.5f, 223.5f);
      if (a) fb[p.idx] = blend565(fb[p.idx], lit ? progCol : TRACK, a);
    }
    return;
  }
  const float rMid = (THIN_IN + THIN_OUT) * 0.5f;
  const float segTurn = n > 0 ? 1.0f / (float)n : 1.0f;
  const float gap = 0.020f;
  uint16_t cols[MAX_REVIEW];
  for (uint8_t i = 0; i < n && i < MAX_REVIEW; i++) {
    if (st[i].checked) {
      cols[i] = (n == 1 || i == sel) ? progCol : blend565(BLACK, progCol, 90);
    } else if (n == 1) {
      cols[i] = blend565(BLACK, INK, (uint8_t)(breath * 230.0f));
    } else if (i == sel) {
      cols[i] = blend565(BLACK, INK, (uint8_t)(breath * 235.0f));
    } else {
      cols[i] = blend565(BLACK, INK, 64);
    }
  }
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r < THIN_IN - 1.0f || r > THIN_OUT + 1.0f) continue;
    if (n <= 1) {
      const uint8_t a = n ? edgeAlpha(r, THIN_IN, THIN_OUT) : edgeAlpha(r, 220.5f, 223.5f);
      if (a) fb[p.idx] = blend565(fb[p.idx], n ? cols[0] : TRACK, a);
      continue;
    }
    const float turn = p.ang / 65536.0f;
    int8_t seg = (int8_t)(turn * n);
    if (seg >= n) seg = n - 1;
    const float segMid = (seg + 0.5f) * segTurn;
    const float arc = 2.0f * (float)M_PI * r;
    const float hs = (segTurn - gap) * 0.5f * arc;
    const float hr = (seg == sel) ? 2.5f : 1.5f;
    const float dr = fabsf(r - rMid);
    const float ds = fabsf(turn - segMid) * arc;
    const float qs = ds - (hs - hr);
    const float d = qs > 0.0f ? (sqrtf(dr * dr + qs * qs) - hr) : (dr - hr);
    const float al = fminf(1.0f, fmaxf(0.0f, 0.5f - d));
    if (al <= 0.0f) continue;
    fb[p.idx] = blend565(fb[p.idx], cols[seg], (uint8_t)(al * 255.0f));
  }
}

// A slot fills in the app's check pop time (src/motion.h, from the septena
// registry). Arrivals keep their own grow.
static const uint32_t GROW_MS = 700, FILL_MS = MOTION_CHECK_POP_MS;

static bool among(const char (*ids)[16], uint8_t n, const char *id) {
  for (uint8_t i = 0; i < n; i++) if (strcmp(ids[i], id) == 0) return true;
  return false;
}

static void ringOrder(const Snapshot &s, const UiState &ui, int16_t sel, uint32_t ms, uint8_t *order) {
  for (uint8_t i = 0; i < s.count; i++) order[i] = i;
  if (sel >= 0 || !faceGhosting(ui, ms) || !ui.pinId[0] || ui.pinIdx < 0 || ui.pinIdx >= s.count) return;
  int16_t curIdx = -1;
  for (uint8_t i = 0; i < s.count; i++) {
    if (strcmp(s.tasks[i].id, ui.pinId) == 0) { curIdx = i; break; }
  }
  if (curIdx < 0 || curIdx == ui.pinIdx) return;
  const uint8_t pinned = order[curIdx];
  if (curIdx > ui.pinIdx) {
    for (int16_t j = curIdx; j > ui.pinIdx; j--) order[j] = order[j - 1];
  } else {
    for (int16_t j = curIdx; j < ui.pinIdx; j++) order[j] = order[j + 1];
  }
  order[ui.pinIdx] = pinned;
}

static void drawTodayRing(const Snapshot &s, const UiState &ui, int16_t sel, float progress, uint32_t ms,
                          int16_t highlight = -1, uint8_t hlAlpha = 0) {
  static SegStyle st[MAX_TASKS];
  uint8_t order[MAX_TASKS];
  ringOrder(s, ui, sel, ms, order);
  const bool growing = ui.growAt && ms - ui.growAt < GROW_MS;
  const bool filling = ui.fillAt && ms - ui.fillAt < FILL_MS;
  const float g = growing ? easeInOut((float)(ms - ui.growAt) / GROW_MS) : 1;
  const float f = filling ? easeInOut((float)(ms - ui.fillAt) / FILL_MS) : 1;
  auto clusterKey = [](const OrbTask &t) -> const char * {
    if (t.done) return "\x01";
    if (t.inbox || !t.area[0]) return "\x02";
    return t.area;
  };
  uint32_t sig = 0;
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[order[i]];
    st[i] = styleOf(s, t);
    if (filling && t.done && among(ui.fillIds, ui.fillN, t.id)) {
      st[i].hollow = true;
      st[i].fill = f;
    }
    slotW[i] = growing && among(ui.growIds, ui.growN, t.id) ? g : 1;
    const uint8_t prev = (uint8_t)((i + s.count - 1) % s.count);
    slotBreak[i] = s.count > 1 && strcmp(clusterKey(t), clusterKey(s.tasks[order[prev]])) != 0;
    if (slotBreak[i]) sig ^= (1u << (i % 24));
  }
  breakSig = sig;
  slotsMoving = growing;
  drawRing(st, s.count, sel, progress, s.accent, ms, highlight, hlAlpha);
  slotsMoving = false;
}

// Optional Solar 24-hour day track (r = 152.8..156.2 px): 12:00 top, 06:00 left,
// 18:00 right, 00:00 bottom; shows 24h/6h/3h/1h clock breaks, proud calendar
// color blocks (r = 151.3..157.7 px), and a crisp white "now" needle.
static void drawDayRing(const Snapshot &s, uint32_t ms) {
  (void)ms;
  if (!px || !s.dayRing) return;
  const time_t now = time(nullptr);
  if (now < 1700000000) return;
  struct tm lt;
  localtime_r(&now, &lt);
  const float nowMin = (float)(lt.tm_hour * 60 + lt.tm_min) + (float)lt.tm_sec / 60.0f;

  static const float R_MID = 154.5f;
  static const float TRACK_IN = 152.8f, TRACK_OUT = 156.2f;
  static const float CAL_IN = 151.3f, CAL_OUT = 157.7f;
  static const float CAL_HR = (CAL_OUT - CAL_IN) * 0.5f;
  static const float CAL_CAP = 1.2f;
  static const uint16_t quietCol = rgb(0x1B, 0x1B, 0x1A);
  static const uint16_t dayCol = rgb(0x2B, 0x2A, 0x28);
  static const uint16_t elapsedQuietCol = rgb(0x25, 0x24, 0x22);
  static const uint16_t elapsedDayCol = rgb(0x45, 0x43, 0x40);
  const float qFromMin = (float)s.quietFromH * 60.0f;
  const float qToMin = (float)s.quietToH * 60.0f;
  const bool checkQuiet = s.quietFromH != s.quietToH;
  uint16_t *fb = gfx->fb();

  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r < 149.0f || r > 160.5f) continue;

    const float turn = p.ang / 65536.0f;
    const float mPix = fmodf(turn * 1440.0f + 720.0f, 1440.0f);
    const float pxPerMin = (2.0f * (float)M_PI * r) / 1440.0f;
    const bool isQuiet = checkQuiet && (s.quietFromH > s.quietToH
                                            ? (mPix >= qFromMin || mPix < qToMin)
                                            : (mPix >= qFromMin && mPix < qToMin));
    const bool isElapsed = mPix < nowMin;

    // 24h / 6h / 3h / 1h clock breaks & batons around the Solar dial.
    const int nearestH = ((int)lroundf(mPix / 60.0f)) % 24;
    float dmH = fabsf(mPix - (float)nearestH * 60.0f);
    if (dmH > 720.0f) dmH = 1440.0f - dmH;
    const float pxOff = dmH * pxPerMin;

    float breakHalf = 0.0f, tickIn = R_MID, tickOut = R_MID, tickHalfW = 0.0f;
    uint16_t tickCol = 0;
    if (nearestH == 0) {
      breakHalf = 4.0f;
      tickIn = 150.2f; tickOut = 158.8f; tickHalfW = 0.75f;
      tickCol = rgb(0x6E, 0x6B, 0x65);
    } else if (nearestH == 6 || nearestH == 12 || nearestH == 18) {
      breakHalf = 2.6f;
      tickIn = 150.0f; tickOut = 159.0f; tickHalfW = 0.80f;
      tickCol = (nearestH == 12) ? rgb(0x88, 0x85, 0x7E) : rgb(0x72, 0x6F, 0x69);
    } else if (nearestH % 3 == 0) {
      breakHalf = 1.5f;
      tickIn = 151.3f; tickOut = 157.7f; tickHalfW = 0.65f;
      tickCol = rgb(0x5A, 0x57, 0x52);
    } else {
      breakHalf = 0.9f;
      tickIn = 152.2f; tickOut = 156.8f; tickHalfW = 0.55f;
      tickCol = rgb(0x46, 0x44, 0x40);
    }

    const float trackBreak = fminf(1.0f, fmaxf(0.0f, (pxOff - (breakHalf - 0.8f)) / 0.8f));
    const float trackAl = fminf(1.0f, fmaxf(0.0f, fminf(r - TRACK_IN, TRACK_OUT - r) + 0.5f)) * trackBreak;

    const float tickR = fminf(1.0f, fmaxf(0.0f, fminf(r - tickIn, tickOut - r) + 0.5f));
    const float tickW = fminf(1.0f, fmaxf(0.0f, tickHalfW + 0.5f - pxOff));
    const float tickAl = tickR < tickW ? tickR : tickW;

    // Calendar blocks (1.5 px proud on both inner and outer sides of the gray timeline).
    float calAl = 0.0f;
    uint16_t calCol = BLACK;
    const float drCal = fabsf(r - R_MID);
    if (drCal <= CAL_HR + 1.0f) {
      for (uint8_t i = 0; i < s.dayBlockN; i++) {
        const DayBlock &b = s.dayBlocks[i];
        const float spanPx = (float)(b.endMin - b.startMin) * pxPerMin;
        const float trim = fminf(0.40f, fmaxf(0.0f, (spanPx - 1.5f) * 0.2f));
        const float dEdge = fminf(mPix - (float)b.startMin, (float)b.endMin - mPix) * pxPerMin - trim;
        const float qR = drCal - (CAL_HR - CAL_CAP);
        const float qS = CAL_CAP - dEdge;
        const float sd = (qR > 0.0f && qS > 0.0f) ? (hypotf(qR, qS) - CAL_CAP) : ((qR > qS ? qR : qS) - CAL_CAP);
        const float cov = fminf(1.0f, fmaxf(0.0f, 0.5f - sd));
        if (cov <= 0.0f) continue;
        float dim = 1.0f;
        if (nowMin >= (float)b.endMin) dim = 0.38f;
        else if (nowMin > (float)b.startMin && mPix < nowMin) dim = 0.42f;
        const uint16_t bc = dim < 0.99f ? blend565(BLACK, b.color565, (uint8_t)lroundf(dim * 255.0f)) : b.color565;
        if (cov > calAl) { calAl = cov; calCol = bc; }
      }
    }

    uint16_t dst = fb[p.idx];
    if (trackAl > 0.0f) {
      const uint16_t baseCol = isQuiet ? (isElapsed ? elapsedQuietCol : quietCol)
                                       : (isElapsed ? elapsedDayCol : dayCol);
      dst = blend565(dst, baseCol, (uint8_t)lroundf(trackAl * 255.0f));
    }
    if (tickAl > 0.0f) {
      // Minor 1h/3h marks sit behind calendar blocks; 6h/24h baton tips peek cleanly beyond CAL_IN..CAL_OUT.
      const float tickKeep = (nearestH % 6 == 0)
                                 ? (calAl > 0.0f && r >= CAL_IN && r <= CAL_OUT ? (1.0f - calAl) : 1.0f)
                                 : (1.0f - calAl);
      const float ta = tickAl * tickKeep;
      if (ta > 0.0f) dst = blend565(dst, tickCol, (uint8_t)lroundf(ta * 255.0f));
    }
    if (calAl > 0.0f) {
      dst = blend565(dst, calCol, (uint8_t)lroundf(calAl * 255.0f));
    }
    fb[p.idx] = dst;
  }

  const float nowTurn = fmodf(nowMin + 720.0f, 1440.0f) / 1440.0f;
  const float aNow = nowTurn * 2.0f * (float)M_PI;
  const float sa = sinf(aNow), ca = cosf(aNow);
  const float ax = (float)CX + sa * 148.8f, ay = (float)CY - ca * 148.8f;
  const float bx = (float)CX + sa * 160.2f, by = (float)CY - ca * 160.2f;
  const int16_t x0 = (int16_t)fmaxf(0.0f, floorf(fminf(ax, bx) - 5.0f));
  const int16_t x1 = (int16_t)fminf((float)(SCR_W - 1), ceilf(fmaxf(ax, bx) + 5.0f));
  const int16_t y0 = (int16_t)fmaxf(0.0f, floorf(fminf(ay, by) - 5.0f));
  const int16_t y1 = (int16_t)fminf((float)(SCR_H - 1), ceilf(fmaxf(ay, by) + 5.0f));
  for (uint8_t pass = 0; pass < 2; pass++) {
    const float rad = pass ? 1.15f : 2.6f;
    const uint16_t c = pass ? INK : BLACK;
    for (int16_t y = y0; y <= y1; y++) {
      uint16_t *row = fb + (uint32_t)y * SCR_W;
      for (int16_t x = x0; x <= x1; x++) {
        const float d = distSeg(x + 0.5f, y + 0.5f, ax, ay, bx, by);
        const float al = fminf(1.0f, fmaxf(0.0f, rad + 0.5f - d));
        if (al <= 0.0f) continue;
        row[x] = blend565(row[x], c, (uint8_t)lroundf(al * 255.0f));
      }
    }
  }
}

// Inner-cavity radial wave: sweeps cleanly inside the center glass (34 -> 177 px)
// on Done, Added, and Review/Question arrivals, or gently inward on Let go,
// stopping cleanly before the task ring so it never slices across task tiles.
static const uint32_t RADIAL_WAVE_MS = 780;
static void drawRadialWave(uint32_t startMs, uint32_t ms, uint16_t col, bool inward = false) {
  if (!startMs || ms < startMs) return;
  const uint32_t el = ms - startMs;
  if (el >= RADIAL_WAVE_MS) return;
  const float p = (float)el / (float)RADIAL_WAVE_MS;
  const float ease = 1.0f - (1.0f - p) * (1.0f - p) * (1.0f - p);  // cubic ease-out
  const float r0 = 34.0f, r1 = RING_IN - 8.0f;
  const float rad = inward ? r1 - ease * (r1 - r0) : r0 + ease * (r1 - r0);
  const float fade = (p < 0.10f ? p / 0.10f : 1.0f) * (1.0f - p) * 0.72f;
  if (fade <= 0.01f) return;

  const float trail = 18.0f;   // soft trailing wake behind the leading crest
  const float rOuter = fminf(RING_IN - 6.0f, inward ? rad + trail : rad + 3.0f);
  const float rInner = fmaxf(0.0f, inward ? rad - 3.0f : rad - trail);
  const uint16_t crestCol = blend565(col, INK, (uint8_t)((1.0f - p) * 110));
  uint16_t *fb = gfx->fb();

  const int16_t yMin = (int16_t)fmaxf(0.0f, floorf(CY - rOuter));
  const int16_t yMax = (int16_t)fminf((float)(SCR_H - 1), ceilf(CY + rOuter));
  for (int16_t y = yMin; y <= yMax; y++) {
    const float dy = (y + 0.5f) - CY;
    const float dy2 = dy * dy;
    const float out2 = rOuter * rOuter - dy2;
    if (out2 <= 0) continue;
    const int16_t xOut = (int16_t)ceilf(sqrtf(out2));
    const float in2 = rInner * rInner - dy2;
    const int16_t xIn = in2 > 0 ? (int16_t)floorf(sqrtf(in2)) : 0;

    auto paintSpan = [&](int16_t x0, int16_t x1) {
      if (x0 < 0) x0 = 0;
      if (x1 >= SCR_W) x1 = SCR_W - 1;
      uint16_t *row = fb + (uint32_t)y * SCR_W;
      for (int16_t x = x0; x <= x1; x++) {
        const float dx = (x + 0.5f) - CX;
        const float r = hypotf(dx, dy);
        const float behind = inward ? (r - rad) : (rad - r);
        float a = 0;
        if (behind >= -2.5f && behind <= 2.5f) {
          a = fminf(1.0f, (2.5f - fabsf(behind)) / 1.8f);
        } else if (behind > 2.5f && behind < trail) {
          const float u = 1.0f - (behind - 2.5f) / (trail - 2.5f);
          a = u * u * 0.35f;
        }
        a *= fade;
        if (a <= 0.01f) continue;
        const uint16_t c = fabsf(behind) < 2.2f ? crestCol : col;
        row[x] = blend565(row[x], c, (uint8_t)(fminf(1.0f, a) * 255));
      }
    };

    if (xIn > 0) {
      paintSpan(CX - xOut, CX - xIn);
      paintSpan(CX + xIn, CX + xOut);
    } else {
      paintSpan(CX - xOut, CX + xOut);
    }
  }
}

// Subtle circular hold arc inside the Today ring (r = 164..167, inside px[])
// that sweeps smoothly around the glass while an interruption stays visible.
static const float HOLD_ARC_IN = 164.0f, HOLD_ARC_OUT = 167.0f;
static void drawRadialHoldArc(uint32_t startMs, uint32_t durationMs, uint32_t ms, uint16_t col,
                              bool counterclockwise = false) {
  if (!px || !startMs || !durationMs || ms < startMs) return;
  const uint32_t el = ms - startMs;
  if (el >= durationMs) return;
  const float rem = 1.0f - (float)el / (float)durationMs;
  float fade = el < 160 ? (float)el / 160.0f : 1.0f;
  const uint32_t fadeStart = durationMs > MOTION_FADE_OUT_MS ? durationMs - MOTION_FADE_OUT_MS : 0;
  if (el > fadeStart) fade *= 1.0f - (float)(el - fadeStart) / (float)MOTION_FADE_OUT_MS;
  if (fade <= 0.01f) return;
  const uint16_t cutAng = (uint16_t)(fminf(fmaxf(rem, 0.0f), 0.9999f) * 65536.0f);
  const uint8_t maxA = (uint8_t)(fade * 170);
  uint16_t *fb = gfx->fb();
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r < HOLD_ARC_IN - 1 || r > HOLD_ARC_OUT + 1) continue;
    const uint8_t a = edgeAlpha(r, HOLD_ARC_IN, HOLD_ARC_OUT);
    if (!a) continue;
    const bool lit = cutAng > 0 && (counterclockwise ? (p.ang >= (uint16_t)(65536 - cutAng)) : (p.ang <= cutAng));
    const uint16_t c = lit ? col : TRACK;
    const uint8_t al = (uint8_t)((uint16_t)a * (lit ? maxA : (uint8_t)(fade * 90)) / 255);
    if (al) fb[p.idx] = blend565(fb[p.idx], c, al);
  }
}

// One thin circle opening across the ring and fading (Do planned end).
static void drawRippleAt(uint32_t startMs, uint32_t ms, uint16_t col, bool inward = false) {
  drawRadialWave(startMs, ms, col, inward);
}

static int16_t innerChord(int16_t baseline, int16_t *xLeft) {
  const float r = RING_IN - 28;  // keeps the 151 px text chord from before the 36 px band
  const float dy = fabsf(baseline - 8 - CY);
  const float half = dy < r ? sqrtf(r * r - dy * dy) : 0;
  *xLeft = (int16_t)(CX - half);
  return (int16_t)(2 * half);
}

static int16_t reviewChord(int16_t baseline, int16_t *xLeft) {
  const float dy = fabsf(baseline - 8 - CY);
  const float half = dy < REV_R ? sqrtf(REV_R * REV_R - dy * dy) : 0;
  *xLeft = (int16_t)(CX - half);
  return (int16_t)(2 * half);
}

static uint8_t measureWrapped(const AaFont &f, const char *s, TxtWidthFn widthAt,
                              int16_t baseline, int16_t lineH, uint8_t maxLines, bool *allFit) {
  const char *p = s;
  while (*p == ' ') p++;
  uint8_t lines = 0;
  for (; *p && lines < maxLines; lines++) {
    const char *next;
    int16_t xl;
    const int16_t w = widthAt(baseline + lines * lineH, &xl);
    if (w <= 0 || !txtFitLine(f, p, w, &next)) break;
    p = next;
  }
  if (allFit) *allFit = (*p == 0);
  return lines;
}

static void upper(const char *in, char *out, size_t cap) {
  size_t i = 0;
  for (; in[i] && i + 1 < cap; i++) out[i] = (in[i] >= 'a' && in[i] <= 'z') ? in[i] - 32 : in[i];
  out[i] = 0;
}

static void clockText(char *out, size_t cap) {
  const time_t now = time(nullptr);
  if (now < 1700000000) { strlcpy(out, "", cap); return; }
  struct tm t;
  localtime_r(&now, &t);
  strftime(out, cap, "%H:%M", &t);
}

// #24: Evening Done-first window from dailyReviewTime until quietHours.from.
static bool isEvening(const Snapshot &s) {
  const time_t now = time(nullptr);
  if (now < 1700000000) return false;
  struct tm t;
  localtime_r(&now, &t);
  const int curMin = t.tm_hour * 60 + t.tm_min;
  const int revMin = s.dailyReviewH * 60 + s.dailyReviewM;
  const int quietMin = s.quietFromH * 60;
  return curMin >= revMin && curMin < quietMin;
}

static void drawStatusLine(const Snapshot &s, const UiState &ui, uint32_t ms) {
  char line[72] = "";
  uint16_t col = FAINT;
  if (s.error[0] && ms - s.errorMs < 6000) { strlcpy(line, s.error, sizeof(line)); col = OVERDUE; }
  else if (ui.refreshAt && ms - ui.refreshAt < 1500) { strlcpy(line, "Refreshing", sizeof(line)); col = MUTED; }
  else if (s.state == NET_OFFLINE) strlcpy(line, "Offline", sizeof(line));
  else if (s.fetching && !s.fetchedMs) strlcpy(line, "Loading Today", sizeof(line));
  if (line[0]) txtCenter(inter_small, line, CX, CY + 152, col, 1);
}

bool faceGhosting(const UiState &ui, uint32_t ms) {
  return ui.ghostAt && ms - ui.ghostAt < GHOST_MS;
}

bool faceLettingGo(const UiState &ui, uint32_t ms) {
  return ui.letGoAt && ms - ui.letGoAt < GHOST_MS;
}

bool faceAdding(const UiState &ui, uint32_t ms) {
  return ui.addAt && ms - ui.addAt < GHOST_MS;
}

bool faceWhispering(const UiState &ui, uint32_t ms) {
  return ui.whisperAt && ui.whisperId[0] && ms >= ui.whisperAt && ms - ui.whisperAt < WHISPER_SHOW_MS;
}

int16_t faceWhisperIndex(const Snapshot &s, const UiState &ui) {
  if (!ui.whisperAt || !ui.whisperId[0]) return -1;
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    if (strcmp(t.id, ui.whisperId) == 0) {
      return (!t.done && !t.review) ? (int16_t)i : -1;
    }
  }
  return -1;
}

static bool whisperFading(const UiState &ui, uint32_t ms) {
  if (!faceWhispering(ui, ms)) return false;
  const uint32_t el = ms - ui.whisperAt;
  return el < WHISPER_FADE_MS || el > WHISPER_SHOW_MS - WHISPER_FADE_MS;
}

// Dip-to-black cross-fade envelope for Ambient Whisper:
// - First half of fade-in: home fades out; second half: whisper fades in.
// - Steady dwell: home=0, whisper=1, ringHl=1.
// - Reverse on fade-out. Clock on top stays steady throughout.
static void whisperEnvelope(const UiState &ui, uint32_t ms, float *homeKeep, float *whisperKeep, float *ringHl) {
  if (!faceWhispering(ui, ms)) {
    *homeKeep = 1.0f;
    *whisperKeep = 0.0f;
    *ringHl = 0.0f;
    return;
  }
  const uint32_t el = ms - ui.whisperAt;
  const uint32_t half = WHISPER_FADE_MS / 2;
  if (el < WHISPER_FADE_MS) {
    const float p = (float)el / (float)WHISPER_FADE_MS;
    *ringHl = easeInOut(p);
    if (el < half) {
      *homeKeep = 1.0f - easeInOut((float)el / (float)half);
      *whisperKeep = 0.0f;
    } else {
      *homeKeep = 0.0f;
      *whisperKeep = easeInOut((float)(el - half) / (float)half);
    }
  } else if (el > WHISPER_SHOW_MS - WHISPER_FADE_MS) {
    const uint32_t rem = WHISPER_SHOW_MS - el;
    const float p = (float)rem / (float)WHISPER_FADE_MS;
    *ringHl = easeInOut(p);
    if (rem > half) {
      *homeKeep = 0.0f;
      *whisperKeep = easeInOut((float)(rem - half) / (float)half);
    } else {
      *homeKeep = 1.0f - easeInOut((float)rem / (float)half);
      *whisperKeep = 0.0f;
    }
  } else {
    *homeKeep = 0.0f;
    *whisperKeep = 1.0f;
    *ringHl = 1.0f;
  }
}

static void shortDate(const char *ymd, char *out, size_t cap);

// The app's stamp ring on each slot that just filled, done here or on
// another device: one ring opening from the slot, from ringFromScale to
// ringToScale of STAMP_R, ease-out over pulseRingMs (src/motion.h).
static const float STAMP_R = 26;

static bool stamping(const UiState &ui, uint32_t ms) {
  return ui.fillAt && ms - ui.fillAt < STAMP_MS;
}

static void drawStampPulse(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!stamping(ui, ms)) return;
  uint8_t order[MAX_TASKS];
  ringOrder(s, ui, -1, ms, order);
  const float p = fminf(1.0f, (float)(ms - ui.fillAt) / (float)(STAMP_MS));
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(s.count, a0, a1);
  uint16_t *fb = gfx->fb();
  const float out = 1 - (1 - p) * (1 - p);
  const float rad = STAMP_R * (MOTION_RING_FROM_SCALE + (MOTION_RING_TO_SCALE - MOTION_RING_FROM_SCALE) * out);
  const float al0 = (1 - out) * fminf(1.0f, MOTION_RING_OPACITY * 1.45f);
  const uint16_t col = blend565(s.accent, INK, (uint8_t)((1 - out) * 140));
  for (uint8_t g = 0; g < ui.fillN; g++)
    for (uint8_t i = 0; i < s.count; i++) {
      if (strcmp(s.tasks[order[i]].id, ui.fillIds[g]) != 0) continue;
      const float t = (a0[i] + a1[i]) / 2 * 2 * (float)M_PI;
      const float mx = CX + sinf(t) * MARK_R, my = CY - cosf(t) * MARK_R;
      const int16_t reach = (int16_t)(rad + 4);
      for (int16_t y = (int16_t)my - reach; y <= (int16_t)my + reach; y++) {
        if (y < 0 || y >= SCR_H) continue;
        for (int16_t x = (int16_t)mx - reach; x <= (int16_t)mx + reach; x++) {
          if (x < 0 || x >= SCR_W) continue;
          const float d = fabsf(hypotf(x + 0.5f - mx, y + 0.5f - my) - rad);
          const float al = fminf(1, fmaxf(0, 2.2f - d)) * al0;
          if (al <= 0) continue;
          uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
          dst = blend565(dst, col, (uint8_t)(al * 255));
        }
      }
      break;
    }
}

// Distance from point (px, py) to segment (ax, ay)-(bx, by).
static float distSeg(float px0, float py0, float ax, float ay, float bx, float by) {
  const float vx = bx - ax, vy = by - ay;
  const float l2 = vx * vx + vy * vy;
  const float t = l2 > 0 ? fminf(1.0f, fmaxf(0.0f, ((px0 - ax) * vx + (py0 - ay) * vy) / l2)) : 0;
  return hypotf(px0 - (ax + t * vx), py0 - (ay + t * vy));
}

// Signed distance to Septena's canonical rounded-square checkbox
// (TaskCheckbox.swift: cornerRadius = 25% of box size = 0.5 * halfSize).
static inline float sdRoundBox(float px0, float py0, float cx, float cy, float hs) {
  const float cr = hs * 0.5f;
  const float qx = fabsf(px0 - cx) - (hs - cr);
  const float qy = fabsf(py0 - cy) - (hs - cr);
  return hypotf(fmaxf(qx, 0.0f), fmaxf(qy, 0.0f)) + fminf(fmaxf(qx, qy), 0.0f) - cr;
}

// Registry two-stage pop curve (from -> peak -> 1.0 over MOTION_CHECK_POP_MS).
static float springPop(uint32_t el, float fromScale, float peakScale) {
  if (el >= MOTION_CHECK_POP_MS) return 1.0f;
  const float p = (float)el / (float)MOTION_CHECK_POP_MS;
  if (p < 0.55f) {
    return fromScale + (peakScale - fromScale) * easeInOut(p / 0.55f);
  }
  return peakScale + (1.0f - peakScale) * easeInOut((p - 0.55f) / 0.45f);
}

static const uint32_t WITNESS_BODY_MS = GHOST_MS - WITNESS_LEAD_MS;

// Smooth opacity envelope for Beat 2 of a witness moment: quick fade-in, steady
// hold (4.5 s), and MOTION_FADE_OUT_MS (350 ms) exhale at the end.
static float momentAlpha(uint32_t startMs, uint32_t ms) {
  if (ms < startMs) return 0;
  const uint32_t el = ms - startMs;
  if (el >= WITNESS_BODY_MS) return 0;
  float a = 1.0f;
  if (el < 120) a = (float)el / 120.0f;
  const uint32_t fadeStart = WITNESS_BODY_MS > MOTION_FADE_OUT_MS ? WITNESS_BODY_MS - MOTION_FADE_OUT_MS : 0;
  if (el > fadeStart) a *= 1.0f - (float)(el - fadeStart) / (float)MOTION_FADE_OUT_MS;
  return fminf(1.0f, fmaxf(0.0f, a));
}

enum WitnessKind : uint8_t { WITNESS_DONE = 0, WITNESS_ADDED, WITNESS_LET_GO };

// One unified, canonical witness animation for every transient interruption
// (Done, Added, Let go): rounded-square checkbox pop + matching rounded-square
// outward pulse ring + mark pop + gently rising title + smooth fade-out.
// Every timing and scale comes directly from src/motion.h (registry/tokens.json).
static void drawWitnessMoment(uint32_t startMs, uint32_t ms, WitnessKind kind,
                              uint16_t col, const char *label, const char *title, uint8_t n) {
  const uint32_t el = ms - startMs;
  const float fade = momentAlpha(startMs, ms);
  if (fade <= 0) return;

  const float cyBox = (float)(CY - 78);
  const float baseHalf = 24.0f;   // 48x48 canonical rounded square, corner = 12px
  uint16_t *fb = gfx->fb();

  // 1. Canonical rounded-square outward pulse ring (TaskCheckbox.pulseRings).
  if (el < MOTION_PULSE_RING_MS) {
    const float p = (float)el / (float)MOTION_PULSE_RING_MS;
    const float out = 1.0f - (1.0f - p) * (1.0f - p);
    const float rScale = MOTION_RING_FROM_SCALE + (MOTION_RING_TO_SCALE - MOTION_RING_FROM_SCALE) * out;
    const float hs = baseHalf * rScale;
    const float al0 = (1.0f - out) * MOTION_RING_OPACITY * fade;
    const int16_t reach = (int16_t)(hs + 4);
    for (int16_t y = (int16_t)cyBox - reach; y <= (int16_t)cyBox + reach; y++) {
      if (y < 0 || y >= SCR_H) continue;
      for (int16_t x = CX - reach; x <= CX + reach; x++) {
        if (x < 0 || x >= SCR_W) continue;
        const float d = fabsf(sdRoundBox(x + 0.5f, y + 0.5f, (float)CX, cyBox, hs));
        const float al = fminf(1.0f, fmaxf(0.0f, 1.8f - d)) * al0;
        if (al <= 0) continue;
        uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
        dst = blend565(dst, col, (uint8_t)(al * 255));
      }
    }
  }

  // 2. Canonical rounded-square checkbox (filled for Done, hollow for Added & Let go).
  const float boxScale = springPop(el, MOTION_POP_FROM_SCALE, MOTION_POP_PEAK_SCALE);
  const float hs = baseHalf * boxScale;
  const bool filled = (kind == WITNESS_DONE);
  const float strokeW = 3.2f * boxScale;
  const int16_t rBox = (int16_t)(hs + 3);
  for (int16_t y = (int16_t)cyBox - rBox; y <= (int16_t)cyBox + rBox; y++) {
    if (y < 0 || y >= SCR_H) continue;
    for (int16_t x = CX - rBox; x <= CX + rBox; x++) {
      if (x < 0 || x >= SCR_W) continue;
      const float d = sdRoundBox(x + 0.5f, y + 0.5f, (float)CX, cyBox, hs);
      float a = 0;
      if (filled) {
        a = fminf(1.0f, fmaxf(0.0f, 0.5f - d));
      } else {
        const float outer = fminf(1.0f, fmaxf(0.0f, 0.5f - d));
        const float inner = fminf(1.0f, fmaxf(0.0f, d + strokeW + 0.5f));
        a = outer < inner ? outer : inner;
      }
      a *= fade;
      if (a <= 0) continue;
      uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
      dst = blend565(dst, col, (uint8_t)(a * 255));
    }
  }

  // 3. Center mark inside the box on the registry's markFrom -> markPeak -> 1.0 curve.
  const float mScale = springPop(el, MOTION_MARK_FROM_SCALE, MOTION_MARK_PEAK_SCALE);
  const uint16_t markCol = filled ? INK : col;
  const float halfW = 2.4f * mScale;
  const int16_t mBox = (int16_t)(16 * mScale + 4);
  for (int16_t y = (int16_t)cyBox - mBox; y <= (int16_t)cyBox + mBox; y++) {
    if (y < 0 || y >= SCR_H) continue;
    for (int16_t x = CX - mBox; x <= CX + mBox; x++) {
      if (x < 0 || x >= SCR_W) continue;
      float d = 1e6f;
      if (kind == WITNESS_DONE) {
        const float ax = CX - 10.5f * mScale, ay = cyBox + 0.5f * mScale;
        const float bx = CX - 2.5f * mScale,  by = cyBox + 8.5f * mScale;
        const float cx1 = CX + 11.0f * mScale, cy1 = cyBox - 8.5f * mScale;
        const float d1 = distSeg(x + 0.5f, y + 0.5f, ax, ay, bx, by);
        const float d2 = distSeg(x + 0.5f, y + 0.5f, bx, by, cx1, cy1);
        d = d1 < d2 ? d1 : d2;
      } else if (kind == WITNESS_ADDED) {
        const float arm = 10.0f * mScale;
        const float d1 = distSeg(x + 0.5f, y + 0.5f, CX - arm, cyBox, CX + arm, cyBox);
        const float d2 = distSeg(x + 0.5f, y + 0.5f, CX, cyBox - arm, CX, cyBox + arm);
        d = d1 < d2 ? d1 : d2;
      } else {
        const float arm = 9.5f * mScale;
        d = distSeg(x + 0.5f, y + 0.5f, CX - arm, cyBox, CX + arm, cyBox);
      }
      const float al = fminf(1.0f, fmaxf(0.0f, halfW + 0.6f - d)) * fade;
      if (al <= 0) continue;
      uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
      dst = blend565(dst, markCol, (uint8_t)(al * 255));
    }
  }

  // 4. Kicker + title glide smoothly into place on one shared cadence.
  const float tp = fminf(1.0f, (float)el / (float)MOTION_CHECK_POP_MS);
  const float tEase = 1.0f - (1.0f - tp) * (1.0f - tp);
  const int16_t dy = (int16_t)((1.0f - tEase) * 10.0f);
  const uint8_t tAlpha = (uint8_t)(tEase * fade * 255);
  if (tAlpha > 8) {
    if (label && label[0]) txtCenter(inter_small, label, CX, CY - 22 + dy, blend565(BLACK, col, tAlpha), 2);
    txtWrappedFn(inter_title, title, innerChord, CY + 14 + dy, 36, blend565(BLACK, INK, tAlpha), 3);
    if (n > 1) {
      char more[24];
      snprintf(more, sizeof(more), "and %u more", n - 1);
      txtCenter(inter_body, more, CX, CY + 122 + dy, blend565(BLACK, MUTED, tAlpha));
    }
  }
}

static void waitingCounts(const Snapshot &s, uint8_t *reviews, uint8_t *questions) {
  *reviews = s.reviewCount;
  *questions = s.questionCount;
  for (uint8_t i = 0; i < s.reviewN; i++) {
    if (!s.review[i].t.done) continue;
    uint8_t &n = s.review[i].question ? *questions : *reviews;
    if (n) n--;
  }
}

// Choice pills (Review full-screen choices & active Do menu).
static const int16_t ROW_H = 48, ROW_GAP = 14;

uint8_t faceChoiceCount(const ReviewItem &r) { return r.question ? r.optionN : 2; }

static void reviewRowMetrics(const ReviewItem &r, int16_t *rowH, int16_t *rowGap) {
  const uint8_t n = faceChoiceCount(r);
  if (n >= 4) {
    *rowH = 40;
    *rowGap = 10;
  } else if (n == 3) {
    *rowH = 46;
    *rowGap = 12;
  } else {
    *rowH = 52;
    *rowGap = 16;
  }
}

static int16_t rowsTop(const ReviewItem &r) {
  int16_t rowH, rowGap;
  reviewRowMetrics(r, &rowH, &rowGap);
  const uint8_t n = faceChoiceCount(r);
  return CY + 146 - (int16_t)n * (rowH + rowGap) + rowGap;
}

static void pillBox(int16_t topY, uint8_t i, int16_t *x, int16_t *y, int16_t *w) {
  *y = topY + i * (ROW_H + ROW_GAP);
  const float inner = RING_IN - 12;
  const float far = fmaxf(fabsf(*y - CY), fabsf(*y + ROW_H - CY));
  const float half = far < inner ? sqrtf(inner * inner - far * far) : 60;
  *w = (int16_t)fminf(2 * half, 280);
  *x = CX - *w / 2;
}

static void reviewPillBox(const ReviewItem &r, uint8_t i, int16_t *x, int16_t *y, int16_t *w, int16_t *h) {
  int16_t rowH, rowGap;
  reviewRowMetrics(r, &rowH, &rowGap);
  *h = rowH;
  *y = rowsTop(r) + i * (rowH + rowGap);
  const float far = fmaxf(fabsf(*y - CY), fabsf(*y + rowH - CY));
  const float half = far < REV_R ? sqrtf(REV_R * REV_R - far * far) : 80;
  *w = (int16_t)fminf(2 * half, 356.0f);
  *x = CX - *w / 2;
}

int8_t faceChoiceAt(const ReviewItem &r, int16_t tx, int16_t ty) {
  int16_t rowH, rowGap;
  reviewRowMetrics(r, &rowH, &rowGap);
  (void)rowH;
  const int16_t slop = rowGap / 3;
  for (uint8_t i = 0; i < faceChoiceCount(r); i++) {
    int16_t x, y, w, h;
    reviewPillBox(r, i, &x, &y, &w, &h);
    if (tx >= x - 8 && tx < x + w + 8 && ty >= y - slop && ty < y + h + slop) return i;
  }
  return -1;
}

static const int16_t DO_MENU_TOP = CY + 16;

int8_t faceDoMenuAt(int16_t tx, int16_t ty) {
  const int16_t slop = ROW_GAP / 3;
  for (uint8_t i = 0; i < 2; i++) {
    int16_t x, y, w;
    pillBox(DO_MENU_TOP, i, &x, &y, &w);
    if (tx >= x - 8 && tx < x + w + 8 && ty >= y - slop && ty < y + ROW_H + slop) return i;
  }
  return -1;
}

static void drawPill(int16_t x, int16_t y, int16_t w, int16_t h, uint16_t body, uint8_t bodyA,
                     uint16_t fill, float share) {
  uint16_t *fb = gfx->fb();
  const float rad = h / 2.0f;
  for (int16_t py = y; py < y + h; py++)
    for (int16_t pxl = x; pxl < x + w; pxl++) {
      const float cxp = fminf(fmaxf(pxl + 0.5f, x + rad), x + w - rad);
      const float a = fminf(1, rad + 0.5f - hypotf(pxl + 0.5f - cxp, py + 0.5f - (y + rad)));
      if (a <= 0) continue;
      uint16_t &dst = fb[(uint32_t)py * SCR_W + pxl];
      const bool on = share > 0 && pxl - x < w * share;
      dst = blend565(dst, on ? fill : body, (uint8_t)(a * (on ? 255 : bodyA)));
    }
}

static void drawChoices(const Snapshot &s, const ReviewItem &r, int8_t pick, float hold) {
  static const char *const REVIEW_ROWS[] = {"Accept", "Send back"};
  for (uint8_t i = 0; i < faceChoiceCount(r); i++) {
    int16_t x, y, w, h;
    reviewPillBox(r, i, &x, &y, &w, &h);
    const bool on = i == pick;
    drawPill(x, y, w, h, on ? s.accent : INK, on ? 100 : 32, s.accent, on ? hold : 0);
    const char *text = r.question ? r.options[i] : REVIEW_ROWS[i];
    const char *next;
    const uint16_t len = txtFitLine(inter_body, text, w - 32, &next);
    char line[72];
    strlcpy(line, text, len + 1u < sizeof(line) ? len + 1u : sizeof(line));
    if (*next) strlcat(line, "\xE2\x80\xA6", sizeof(line));
    txtCenter(inter_body, line, CX, y + (h + 13) / 2, INK);
  }
}

static const ReviewItem *cardItem(const Snapshot &s, const UiState &ui) {
  if (!ui.cardAt) return nullptr;
  for (uint8_t i = 0; i < s.reviewN; i++) if (strcmp(s.review[i].t.id, ui.cardId) == 0) return &s.review[i];
  return nullptr;
}

static void drawItem(const Snapshot &s, const char *label, const OrbTask &t, const char *note,
                     const char *holdHint, const char *doneHint, float hold);
static void dayName(const char *ymd, char *out, size_t cap);

// #18: Active Do screen (DO_SPEC §7.1).
static void drawDo(const Snapshot &s, const UiState &ui, uint32_t ms) {
  const DoingState &d = s.doing;
  const int64_t nowEpoch = (int64_t)time(nullptr) + d.clockSkewSec;
  int64_t elapsed = d.startedEpoch > 0 && nowEpoch > d.startedEpoch ? nowEpoch - d.startedEpoch : 0;

  float share = 0.0f;
  char timeStr[24] = "";
  if (d.plannedMinutes > 0) {
    const int64_t totalSec = (int64_t)d.plannedMinutes * 60LL;
    if (elapsed < totalSec) {
      share = 1.0f - (float)elapsed / (float)totalSec;
      const uint32_t remMin = (uint32_t)((totalSec - elapsed + 59) / 60);
      if (remMin >= 60) snprintf(timeStr, sizeof(timeStr), "%uh %02um left", remMin / 60, remMin % 60);
      else snprintf(timeStr, sizeof(timeStr), "%um left", remMin);
    } else {
      share = 0.0f;
      const uint32_t min = (uint32_t)(elapsed / 60);
      if (min >= 60) snprintf(timeStr, sizeof(timeStr), "%uh %02um", min / 60, min % 60);
      else snprintf(timeStr, sizeof(timeStr), "%um", min);
    }
  } else {
    share = (float)(elapsed % 3600) / 3600.0f;
    const uint32_t min = (uint32_t)(elapsed / 60);
    if (min >= 60) snprintf(timeStr, sizeof(timeStr), "%uh %02um", min / 60, min % 60);
    else snprintf(timeStr, sizeof(timeStr), "%um", min);
  }

  drawDoRing(s, share, ui.hold > 0 ? ui.hold : -1.0f, ms);
  if (ui.doPulseAt) drawRippleAt(ui.doPulseAt, ms, s.accent);

  uint8_t reviews, questions;
  waitingCounts(s, &reviews, &questions);
  if (reviews || questions) {
    char need[28];
    if (!questions) snprintf(need, sizeof(need), "%u to review", reviews);
    else if (!reviews) snprintf(need, sizeof(need), "%u question%s", questions, questions == 1 ? "" : "s");
    else snprintf(need, sizeof(need), "%u need you", reviews + questions);
    txtCenter(inter_small, need, CX, CY - 130, HINT, 1);
  }

  if (ui.doMenu) {
    txtCenter(inter_small, "DOING", CX, CY - 96, s.accent, 2);
    txtWrappedFn(inter_title, d.title, innerChord, CY - 54, 34, INK, 2);
    static const char *const ROWS[] = {"Stop for now", "Keep going"};
    for (uint8_t i = 0; i < 2; i++) {
      int16_t x, y, w;
      pillBox(DO_MENU_TOP, i, &x, &y, &w);
      drawPill(x, y, w, ROW_H, i == 0 ? s.accent : INK, i == 0 ? 75 : 34, s.accent, 0);
      txtCenter(inter_body, ROWS[i], CX, y + (ROW_H + 13) / 2, INK);
    }
    drawStatusLine(s, ui, ms);
    return;
  }

  char clock[8];
  clockText(clock, sizeof(clock));
  txtCenter(inter_body, clock, CX, CY - 102, MUTED);
  txtCenter(inter_small, ui.hold > 0 ? "KEEP HOLDING" : "DOING", CX, CY - 70, s.accent, 2);
  txtWrappedFn(inter_title, d.title, innerChord, CY - 22, 36, INK, 3);
  txtCenter(inter_title, timeStr, CX, CY + 90, MUTED);
  txtCenter(inter_small, ui.hold > 0 ? "Release to cancel" : "Hold to finish  \xE2\x80\xA2  Tap to stop",
            CX, CY + 124, ui.hold > 0 ? s.accent : HINT, 1);
  drawStatusLine(s, ui, ms);
}

static void drawHome(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (const ReviewItem *r = cardItem(s, ui)) {
    drawTodayRing(s, ui, -1, !r->t.done && ui.hold > 0 ? ui.hold : -1, ms);
    drawRadialWave(ui.cardAt, ms, INK, false);
    if (!r->t.done && ui.hold <= 0) drawRadialHoldArc(ui.cardAt, 8000, ms, INK, false);
    if (r->question) {
      OrbTask asked = r->t;
      strlcpy(asked.title, r->note, sizeof(asked.title));
      drawItem(s, "YOUR AGENT ASKS", asked, r->t.title, "Tap to answer", "Answered", 0);
    } else {
      drawItem(s, "REVIEW REQUESTED", r->t, r->note[0] ? r->note : "Ready for review", "Hold to accept",
               "Accepted", ui.hold);
    }
    if (ui.cardN > 1 && !r->t.done) {
      char more[24];
      snprintf(more, sizeof(more), "and %u more", ui.cardN - 1);
      txtCenter(inter_small, more, CX, CY + 140, FAINT, 1);
    }
    return;
  }
  // #18: Active Do takes over the home face.
  if (s.doing.active) {
    drawDo(s, ui, ms);
    return;
  }

  // Ambient whisper & 3-beat witness choreography on Today home.
  const bool ghosting = faceGhosting(ui, ms);
  const bool lettingGo = faceLettingGo(ui, ms);
  const bool adding = faceAdding(ui, ms);
  const bool witnessActive = ghosting || lettingGo || adding;
  const uint32_t wAt = ghosting ? ui.ghostAt : lettingGo ? ui.letGoAt : adding ? ui.addAt : 0;
  const uint32_t wEl = witnessActive && ms >= wAt ? (ms - wAt) : 0;
  const bool witnessBody = witnessActive && wEl >= WITNESS_LEAD_MS;

  const int16_t whisperIdx = (!witnessActive && !isEvening(s)) ? faceWhisperIndex(s, ui) : -1;
  float homeKeep = 1.0f, whisperKeep = 0.0f, ringHl = 0.0f;
  if (whisperIdx >= 0) whisperEnvelope(ui, ms, &homeKeep, &whisperKeep, &ringHl);
  else if (witnessActive && !witnessBody) {
    // Beat 1: keep old count solid while ring tile fills + stamps + spotlights, then fade cleanly.
    homeKeep = wEl < 220 ? 1.0f : fmaxf(0.0f, 1.0f - easeInOut((float)(wEl - 220) / (float)(WITNESS_LEAD_MS - 220)));
  }

  int16_t ringHighlight = whisperIdx;
  uint8_t ringHighlightAlpha = (uint8_t)(ringHl * 255.0f);
  if (witnessActive && ui.spotlightId[0]) {
    uint8_t order[MAX_TASKS];
    ringOrder(s, ui, -1, ms, order);
    int16_t spotIdx = -1;
    for (uint8_t i = 0; i < s.count; i++) {
      if (strcmp(s.tasks[order[i]].id, ui.spotlightId) == 0) { spotIdx = i; break; }
    }
    if (spotIdx >= 0) {
      float env = wEl < 120 ? (float)wEl / 120.0f : 1.0f;
      const uint32_t fadeStart = GHOST_MS > MOTION_FADE_OUT_MS ? GHOST_MS - MOTION_FADE_OUT_MS : 0;
      if (wEl > fadeStart) env *= fmaxf(0.0f, 1.0f - (float)(wEl - fadeStart) / (float)MOTION_FADE_OUT_MS);
      ringHighlight = spotIdx;
      ringHighlightAlpha = (uint8_t)lroundf(fminf(1.0f, fmaxf(0.0f, env)) * 140.0f);
    }
  }

  drawTodayRing(s, ui, -1, -1, ms, ringHighlight, ringHighlightAlpha);
  drawStampPulse(s, ui, ms);
  if (s.dayRing && !witnessBody && ui.hold <= 0) drawDayRing(s, ms);

  if (witnessBody) {
    const uint32_t beat2At = wAt + WITNESS_LEAD_MS;
    if (ghosting) {
      drawRadialWave(beat2At, ms, s.accent, false);
      drawRadialHoldArc(beat2At, WITNESS_BODY_MS, ms, s.accent, false);
      drawWitnessMoment(beat2At, ms, WITNESS_DONE, s.accent, "DONE", ui.ghostTitle, ui.ghostN);
    } else if (lettingGo) {
      drawRadialWave(beat2At, ms, MUTED, true);
      drawRadialHoldArc(beat2At, WITNESS_BODY_MS, ms, MUTED, true);
      drawWitnessMoment(beat2At, ms, WITNESS_LET_GO, MUTED, "LET GO", ui.letGoTitle, ui.letGoN);
    } else {
      char label[48] = "ADDED";
      if (ui.addWho[0]) {
        char who[28];
        upper(ui.addWho, who, sizeof(who));
        snprintf(label, sizeof(label), "ADDED BY %s", who);
      }
      drawRadialWave(beat2At, ms, s.accent, false);
      drawRadialHoldArc(beat2At, WITNESS_BODY_MS, ms, s.accent, false);
      drawWitnessMoment(beat2At, ms, WITNESS_ADDED, s.accent, label, ui.addTitle, ui.addN);
    }
    return;
  }

  // Time on top, whisper-quiet.
  char clock[8];
  clockText(clock, sizeof(clock));
  txtCenter(inter_body, clock, CX, CY - 106, MUTED);

  if (!s.fetchedMs) {
    txtCenter(inter_title, "Septena", CX, CY + 20, MUTED);
    drawStatusLine(s, ui, ms);
    return;
  }

  uint8_t open = 0, stuck = 0, pastDue = 0, due = 0;
  char next[11] = "";
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    if (t.done) continue;
    open++;
    if (t.stuck) stuck++;
    if (t.dueState == DUE_PAST) pastDue++;
    else if (t.dueState == DUE_TODAY) due++;
    else if (t.dueState == DUE_SOON && t.deadline[0] && (!next[0] || strcmp(t.deadline, next) < 0))
      strlcpy(next, t.deadline, sizeof(next));
  }

  const uint16_t serverTotal = (uint16_t)s.openTotal + (uint16_t)s.doneTodayCount;
  const bool ringCapped = s.doneKnown && serverTotal > s.count && s.count >= MAX_TASKS;
  const uint16_t liveOpen = ringCapped ? s.openTotal : open;
  const uint16_t liveTotal = ringCapped ? serverTotal : s.count;
  const bool keepPrev = ui.holdOldCount && ui.prevOpenCount >= 0;
  const bool steppingCount = !keepPrev && ui.countStepAt && ms >= ui.countStepAt &&
                             (ms - ui.countStepAt) < COUNT_STEP_MS && ui.prevOpenCount >= 0 &&
                             ui.prevOpenCount != (int16_t)liveOpen;
  const uint16_t openShown = keepPrev ? (uint16_t)ui.prevOpenCount : liveOpen;
  const uint16_t totalShown = keepPrev && ui.prevTotalCount >= 0 ? (uint16_t)ui.prevTotalCount : liveTotal;

  // Ambient Whisper: calm periodic surfacing of one curated open Today task.
  if (whisperIdx >= 0 && whisperKeep > 0.01f && open > 0) {
    const OrbTask &wt = s.tasks[whisperIdx];
    const uint8_t wa = (uint8_t)(whisperKeep * 255.0f);
    char kicker[56] = "UP NEXT";
    uint16_t kcol = MUTED;
    char areaUp[40] = "";
    if (wt.inbox) strlcpy(areaUp, "INBOX", sizeof(areaUp));
    else if (wt.area[0]) upper(wt.area, areaUp, sizeof(areaUp));
    if (wt.starred) {
      if (areaUp[0]) snprintf(kicker, sizeof(kicker), "STARRED  \xE2\x80\xA2  %s", areaUp);
      else strlcpy(kicker, "STARRED", sizeof(kicker));
      kcol = STARRED;
    } else if (areaUp[0]) {
      strlcpy(kicker, areaUp, sizeof(kicker));
    }
    txtCenter(inter_small, kicker, CX, CY - 70, blend565(BLACK, kcol, wa), 2);

    int16_t lines = 0;
    for (const char *p = wt.title; *p && lines < 3; lines++) {
      const char *nx;
      int16_t xl;
      if (!txtFitLine(inter_title, p, innerChord(CY - 18 + lines * 36, &xl), &nx)) break;
      p = nx;
    }
    const int16_t top = CY - 10 - (lines > 1 ? (lines - 1) * 16 : 0);
    txtWrappedFn(inter_title, wt.title, innerChord, top, 36, blend565(BLACK, INK, wa), 3);

    char subLine[48] = "";
    uint16_t subCol = MUTED;
    if (wt.dueState == DUE_PAST && wt.deadline[0]) {
      char when[16];
      shortDate(wt.deadline, when, sizeof(when));
      snprintf(subLine, sizeof(subLine), "Overdue (%s)", when);
      subCol = OVERDUE;
    } else if (wt.dueState == DUE_TODAY) {
      strlcpy(subLine, "Due today", sizeof(subLine));
      subCol = OVERDUE;
    }
    if (subLine[0]) {
      txtCenter(inter_body, subLine, CX, CY + 78, blend565(BLACK, subCol, wa));
    }
    char foot[40];
    snprintf(foot, sizeof(foot), "%u of %u  \xE2\x80\xA2  Tap to open", openShown, totalShown);
    txtCenter(inter_small, foot, CX, subLine[0] ? CY + 108 : CY + 96, blend565(BLACK, HINT, wa), 1);
    drawStatusLine(s, ui, ms);
    return;
  }
  if (whisperIdx >= 0 && homeKeep <= 0.01f) {
    drawStatusLine(s, ui, ms);
    return;
  }
  const uint8_t ha = (uint8_t)(homeKeep * 255.0f);

  // Bottom notice pair: agent attention / working + deadline / aging, grouped tightly together.
  uint8_t reviews, questions;
  waitingCounts(s, &reviews, &questions);
  char notice1[40] = "";
  uint16_t col1 = INK;
  if (reviews || questions) {
    if (!questions) snprintf(notice1, sizeof(notice1), "%u to review", reviews);
    else if (!reviews) snprintf(notice1, sizeof(notice1), "%u question%s", questions, questions == 1 ? "" : "s");
    else snprintf(notice1, sizeof(notice1), "%u need you", reviews + questions);
    col1 = INK;
  } else if (s.workingCount > 0) {
    snprintf(notice1, sizeof(notice1), "%u agent%s working", s.workingCount, s.workingCount == 1 ? "" : "s");
    col1 = MUTED;
  }

  // Day-cleared face: settled summary of what moved (never "0 done"), plus any waiting notice below.
  if (!s.count || (!openShown && !steppingCount)) {
    txtCenter(inter_title, "Today is clear", CX, CY - 6, s.accent);
    char moved[48] = "";
    if (s.doneTodayCount && s.letGoTodayCount)
      snprintf(moved, sizeof(moved), "%u done, %u let go", s.doneTodayCount, s.letGoTodayCount);
    else if (s.doneTodayCount)
      snprintf(moved, sizeof(moved), "%u done", s.doneTodayCount);
    else if (s.letGoTodayCount)
      snprintf(moved, sizeof(moved), "%u let go", s.letGoTodayCount);
    if (moved[0]) txtCenter(inter_body, moved, CX, CY + 30, INK);
    if (notice1[0]) txtCenter(inter_body, notice1, CX, CY + 84, col1);
    drawStatusLine(s, ui, ms);
    return;
  }

  // Hero count in optical center: no "today", "of X" in white (INK) matching the number.
  char num[8], sub[40];
  if (isEvening(s) && (s.doneTodayCount > 0 || s.letGoTodayCount > 0)) {
    if (s.doneTodayCount > 0) {
      snprintf(num, sizeof(num), "%u", s.doneTodayCount);
      snprintf(sub, sizeof(sub), "done  \xE2\x80\xA2  %u left", openShown);
    } else {
      snprintf(num, sizeof(num), "%u", s.letGoTodayCount);
      snprintf(sub, sizeof(sub), "let go  \xE2\x80\xA2  %u left", openShown);
    }
    txtCenter(inter_big, num, CX, CY - 2, blend565(BLACK, s.accent, ha));
    txtCenter(inter_body, sub, CX, CY + 32, blend565(BLACK, INK, ha));
  } else if (steppingCount) {
    // Beat 3: smooth hand-off from pre-event count to new count with subtle accent glint.
    const float cp = (float)(ms - ui.countStepAt) / (float)COUNT_STEP_MS;
    if (cp < 0.35f) {
      const uint8_t oa = (uint8_t)lroundf((1.0f - easeInOut(cp / 0.35f)) * (float)ha);
      if (oa > 6) {
        snprintf(num, sizeof(num), "%u", (uint16_t)ui.prevOpenCount);
        const uint16_t prevTot = ui.prevTotalCount >= 0 ? (uint16_t)ui.prevTotalCount : totalShown;
        if (s.doneKnown) snprintf(sub, sizeof(sub), "of %u", prevTot);
        else strlcpy(sub, "left", sizeof(sub));
        txtCenter(inter_big, num, CX, CY - 2, blend565(BLACK, INK, oa));
        txtCenter(inter_title, sub, CX, CY + 36, blend565(BLACK, INK, oa));
      }
    } else {
      const float inP = easeInOut((cp - 0.35f) / 0.65f);
      const uint8_t na = (uint8_t)lroundf(inP * (float)ha);
      const uint16_t glint = blend565(INK, s.accent, (uint8_t)lroundf((1.0f - inP) * 150.0f));
      if (liveOpen > 0) {
        if (na > 6) {
          snprintf(num, sizeof(num), "%u", liveOpen);
          if (s.doneKnown) snprintf(sub, sizeof(sub), "of %u", liveTotal);
          else strlcpy(sub, "left", sizeof(sub));
          txtCenter(inter_big, num, CX, CY - 2, blend565(BLACK, glint, na));
          txtCenter(inter_title, sub, CX, CY + 36, blend565(BLACK, INK, na));
        }
      } else if (na > 6) {
        txtCenter(inter_title, "Today is clear", CX, CY - 6, blend565(BLACK, s.accent, na));
      }
    }
  } else {
    snprintf(num, sizeof(num), "%u", openShown);
    if (s.doneKnown) snprintf(sub, sizeof(sub), "of %u", totalShown);
    else strlcpy(sub, "left", sizeof(sub));
    txtCenter(inter_big, num, CX, CY - 2, blend565(BLACK, INK, ha));
    txtCenter(inter_title, sub, CX, CY + 36, blend565(BLACK, INK, ha));
  }

  // Second notice: overdue & due today in canonical app red (#FF453A).
  char notice2[48] = "";
  uint16_t col2 = MUTED;
  if (pastDue && due) { snprintf(notice2, sizeof(notice2), "%u overdue, %u due", pastDue, due); col2 = OVERDUE; }
  else if (pastDue) { snprintf(notice2, sizeof(notice2), "%u overdue", pastDue); col2 = OVERDUE; }
  else if (due) { snprintf(notice2, sizeof(notice2), "%u due today", due); col2 = OVERDUE; }
  else if (stuck) { snprintf(notice2, sizeof(notice2), "%u need%s a look", stuck, stuck == 1 ? "s" : ""); col2 = MUTED; }
  else if (next[0]) {
    char when[24];
    dayName(next, when, sizeof(when));
    snprintf(notice2, sizeof(notice2), "Next due %s", when);
  }

  if (notice1[0] && notice2[0]) {
    txtCenter(inter_body, notice1, CX, CY + 82, blend565(BLACK, col1, ha));
    txtCenter(inter_body, notice2, CX, CY + 108, blend565(BLACK, col2, ha));
  } else if (notice1[0]) {
    txtCenter(inter_body, notice1, CX, CY + 92, blend565(BLACK, col1, ha));
  } else if (notice2[0]) {
    txtCenter(inter_body, notice2, CX, CY + 92, blend565(BLACK, col2, ha));
  }
  drawStatusLine(s, ui, ms);
}

static const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
static void shortDate(const char *ymd, char *out, size_t cap) {
  int y, m, d;
  if (sscanf(ymd, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12) snprintf(out, cap, "%d %s", d, MONTHS[m - 1]);
  else strlcpy(out, ymd, cap);
}

static void drawTask(const Snapshot &s, const UiState &ui, uint32_t ms) {
  const OrbTask &t = s.tasks[ui.sel];
  drawTodayRing(s, ui, ui.sel, t.done ? -1 : ui.hold, ms);

  char label[64];
  upper(t.inbox ? "Inbox" : t.area, label, sizeof(label));
  txtCenter(inter_small, label, CX, CY - 92, MUTED, 2);
  if (t.starred) drawStar(CX, CY - 122, 10, STARRED);

  const char *note = "";
  if (t.review)
    for (uint8_t i = 0; i < s.reviewN; i++)
      if (strcmp(s.review[i].t.id, t.id) == 0) note = s.review[i].note;

  int16_t lines = 0;
  for (const char *p = t.title; *p && lines < 3; lines++) {
    const char *next;
    int16_t xl;
    const int16_t w = innerChord(CY - 40 + lines * 36, &xl);
    if (!txtFitLine(inter_title, p, w, &next)) break;
    p = next;
  }
  if (note[0] && lines > 2) lines = 2;
  const int16_t top = CY - 40 - (lines > 1 ? (lines - 1) * 18 : 0) + 18 - (note[0] ? 14 : 0);
  txtWrappedFn(inter_title, t.title, innerChord, top, 36, t.done ? MUTED : INK, note[0] ? 2 : 3);
  if (note[0]) txtWrappedFn(inter_small, note, innerChord, CY + 30, 18, MUTED, 3);

  char meta[56] = "";
  uint16_t mcol = MUTED;
  char when[16] = "";
  if (t.deadline[0]) shortDate(t.deadline, when, sizeof(when));
  if (t.done) { strlcpy(meta, "Done", sizeof(meta)); mcol = s.accent; }
  else if (t.review) { strlcpy(meta, "Ready for review", sizeof(meta)); mcol = s.accent; }
  else if (t.working) { strlcpy(meta, "Agent working", sizeof(meta)); mcol = s.accent; }
  else if (t.waitingOn[0]) { snprintf(meta, sizeof(meta), "Waiting on %s", t.waitingOn); mcol = MUTED; }
  else if (t.dueState == DUE_PAST) { snprintf(meta, sizeof(meta), "Overdue (%s)", when); mcol = OVERDUE; }
  else if (t.dueState == DUE_TODAY) { strlcpy(meta, "Due today", sizeof(meta)); mcol = OVERDUE; }
  else if (t.dueState == DUE_SOON && !t.stuck) {
    char day[24];
    dayName(t.deadline, day, sizeof(day));
    snprintf(meta, sizeof(meta), "Due %s", day);
  } else if (t.days >= 1) {
    snprintf(meta, sizeof(meta), "On Today %u day%s", t.days, t.days == 1 ? "" : "s");
  } else if (t.deadline[0]) {
    snprintf(meta, sizeof(meta), "Due %s", when);
  }
  if (meta[0] && !note[0]) txtCenter(inter_body, meta, CX, CY + 70, mcol);

  const char *hint = t.done      ? ""
                   : ui.hold > 0 ? "Keep holding"
                   : t.review    ? "Hold to accept"
                                 : "Hold: finish  \xE2\x80\xA2  2x tap: Do";
  if (hint[0]) txtCenter(inter_small, hint, CX, CY + 108, ui.hold > 0 ? s.accent : HINT, 1);
}

static const char *WEEKDAYS[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
static void dayName(const char *ymd, char *out, size_t cap) {
  int y = 0, m = 0, d = 0;
  sscanf(ymd, "%d-%d-%d", &y, &m, &d);
  struct tm t = {};
  t.tm_year = y - 1900;
  t.tm_mon = m - 1;
  t.tm_mday = d;
  t.tm_hour = 12;
  t.tm_isdst = -1;
  mktime(&t);
  snprintf(out, cap, "%s %d %s", WEEKDAYS[t.tm_wday], d, (m >= 1 && m <= 12) ? MONTHS[m - 1] : "");
}

static void drawItem(const Snapshot &s, const char *label, const OrbTask &t, const char *note,
                     const char *holdHint, const char *doneHint, float hold) {
  txtCenter(inter_small, label, CX, CY - 104, MUTED, 2);
  if (t.starred) drawStar(CX, CY - 132, 9, STARRED);
  const uint8_t maxTitle = note[0] ? 2 : 3;
  int16_t lines = 0;
  for (const char *p = t.title; *p && lines < maxTitle; lines++) {
    const char *next;
    int16_t xl;
    if (!txtFitLine(inter_title, p, innerChord(CY - 40 + lines * 36, &xl), &next)) break;
    p = next;
  }
  const int16_t top = CY - 30 - (lines > 1 ? (lines - 1) * 18 : 0) - (note[0] ? 18 : 0);
  txtWrappedFn(inter_title, t.title, innerChord, top, 36, t.done ? MUTED : INK, maxTitle);
  if (note[0]) txtWrappedFn(inter_small, note, innerChord, CY + 34, 18, MUTED, 3);
  const char *hint = t.done ? doneHint : hold > 0 ? "Keep holding" : holdHint;
  txtCenter(inter_small, hint, CX, CY + 118, t.done ? s.accent : hold > 0 ? s.accent : HINT, 1);
}

static void drawReview(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!s.reviewN) {
    drawThinRing(nullptr, 0, -1, -1.0f, s.accent, ms);
    txtCenter(inter_small, "REVIEW", CX, CY - 104, MUTED, 2);
    txtCenter(inter_title, "Nothing to review", CX, CY, INK);
    txtCenter(inter_body, "Agents hand work back here", CX, CY + 34, MUTED);
    return;
  }
  SegStyle st[MAX_REVIEW];
  for (uint8_t i = 0; i < s.reviewN; i++) {
    const OrbTask &t = s.review[i].t;
    st[i] = {t.done ? s.accent : INK, false, false, false, false, s.accent, 0.0f, 0, 0.0f, t.done};
  }
  const int16_t sel = ui.reviewSel >= 0 && ui.reviewSel < s.reviewN ? ui.reviewSel : 0;
  const OrbTask &t = s.review[sel].t;
  memset(slotBreak, 0, sizeof(slotBreak));
  breakSig = 0;
  drawThinRing(st, s.reviewN, sel, t.done ? -1.0f : ui.hold, s.accent, ms);
  const ReviewItem &r = s.review[sel];
  if (t.done) {
    static const char *const DONE[] = {"", "Accepted", "Sent back", "Answered"};
    txtCenter(inter_small, r.question ? "YOUR AGENT ASKED" : "REVIEW", CX, CY - 130, MUTED, 2);
    bool fit = false;
    uint8_t lines = measureWrapped(inter_title, t.title, reviewChord, CY - 24, 36, 3, &fit);
    if (!lines) lines = 1;
    const int16_t top = CY - 12 - (lines - 1) * 18;
    txtWrappedFn(inter_title, t.title, reviewChord, top, 36, MUTED, 3);
    txtCenter(inter_small, DONE[r.handled], CX, CY + 120, s.accent, 1);
    return;
  }
  char label[48];
  if (s.reviewN > 1) snprintf(label, sizeof(label), "%s %u OF %u", r.question ? "ASKS" : "REVIEW", sel + 1, s.reviewN);
  else strlcpy(label, r.question ? "YOUR AGENT ASKS" : "REVIEW REQUESTED", sizeof(label));
  txtCenter(inter_small, label, CX, CY - 160, MUTED, 2);
  const int8_t pick = r.question ? ui.pick : ui.pick < 0 ? 0 : ui.pick;
  const int16_t choicesTop = rowsTop(r);
  if (r.question) {
    const char *next;
    int16_t xl;
    const uint16_t len = txtFitLine(inter_small, t.title, reviewChord(CY - 134, &xl) - 12, &next);
    char line[112];
    strlcpy(line, t.title, len + 1u < sizeof(line) ? len + 1u : sizeof(line));
    if (*next) strlcat(line, "\xE2\x80\xA6", sizeof(line));
    txtCenter(inter_small, line, CX, CY - 134, HINT);

    const char *q = r.note[0] ? r.note : t.title;
    const int16_t contentTop = CY - 114;
    const int16_t contentBot = choicesTop - 14;
    const int16_t availH = contentBot - contentTop;
    const uint8_t maxTitleLines = availH >= 34 ? (uint8_t)(availH / 34 < 3 ? availH / 34 : 3) : 0;
    bool titleFits = false;
    uint8_t titleLines = maxTitleLines
                             ? measureWrapped(inter_title, q, reviewChord, contentTop, 34, maxTitleLines, &titleFits)
                             : 0;
    if (titleFits && titleLines >= 1) {
      const int16_t startY = (contentTop + contentBot) / 2 - (titleLines - 1) * 17 + 11;
      txtWrappedFn(inter_title, q, reviewChord, startY, 34, INK, titleLines);
    } else {
      uint8_t maxBody = availH >= 25 ? (uint8_t)(availH / 25) : 1;
      if (maxBody > 6) maxBody = 6;
      bool bodyFits = false;
      uint8_t bodyLines = measureWrapped(inter_body, q, reviewChord, contentTop, 25, maxBody, &bodyFits);
      (void)bodyFits;
      if (!bodyLines) bodyLines = 1;
      const int16_t startY = (contentTop + contentBot) / 2 - (bodyLines - 1) * 12 + 7;
      txtWrappedFn(inter_body, q, reviewChord, startY, 25, INK, maxBody);
    }
  } else {
    bool titleFit = false;
    uint8_t titleLines = measureWrapped(inter_title, t.title, reviewChord, CY - 104, 34, 2, &titleFit);
    (void)titleFit;
    if (!titleLines) titleLines = 1;
    const int16_t titleY = (titleLines == 1) ? CY - 90 : CY - 104;
    txtWrappedFn(inter_title, t.title, reviewChord, titleY, 34, INK, 2);

    const char *note = r.note[0] ? r.note : "Ready for review";
    const int16_t noteTop = titleY + titleLines * 34 + 8;
    const int16_t noteAvail = choicesTop - 14 - noteTop;
    const uint8_t maxBody = noteAvail >= 25 ? (uint8_t)(noteAvail / 25) : 1;
    bool bodyFits = false;
    measureWrapped(inter_body, note, reviewChord, noteTop, 25, maxBody, &bodyFits);
    if (bodyFits || maxBody < 2) {
      txtWrappedFn(inter_body, note, reviewChord, noteTop, 25, MUTED, maxBody);
    } else {
      txtWrappedFn(inter_small, note, reviewChord, noteTop, 19, MUTED, 5);
    }
  }
  drawChoices(s, r, pick, ui.hold);
  const char *hint = ui.hold > 0 ? "Keep holding"
                     : pick < 0  ? (r.moreOptions ? "More on your phone" : "Tap to choose")
                     : r.question ? "Hold to answer"
                     : pick == 0  ? "Hold to accept"
                                  : "Hold to send back";
  txtCenter(inter_small, hint, CX, CY + 172, ui.hold > 0 ? s.accent : HINT, 1);
}

// Today cleared: the app's `.burst` (CommitMotion.swift BurstFlourish). A ring
// punches out from the center while sparks explode outward, spin, and drift
// down under a touch of gravity. Every number is the registry's
// motion.cleared (src/motion.h). The tokens are phone points; BURST_PT maps
// a point to orb pixels so the burst fills the round face, and BURST_SIZE
// keeps the sparks as big to the eye as on a phone (the orb's pixels are smaller).
static const float BURST_PT = 1.3f, BURST_SIZE = 1.5f;
static const uint32_t BURST_MS =
    MOTION_CLEARED_TRAVEL_MS > MOTION_CLEARED_CORE_POP_MS ? MOTION_CLEARED_TRAVEL_MS : MOTION_CLEARED_CORE_POP_MS;

// clearedAt can lie in the future: main.cpp waits for the witness card or
// stamp of the same completion. Pending counts as celebrating, so the frame
// loop keeps running and nothing else takes the face meanwhile.
bool faceCelebrating(const UiState &ui, uint32_t ms) {
  return ui.clearedAt && (int32_t)(ms - ui.clearedAt) < (int32_t)BURST_MS;
}

struct Spark {
  float ex, ey;     // end offset, px (y down)
  float half;       // half size, px
  float spin;       // end rotation, radians
  bool rect;        // rounded square, else dot
};
static Spark sparks[MOTION_CLEARED_SPARK_COUNT];
static uint32_t sparksFor = 0;

// Seeded once per celebration, so every frame draws the same burst.
static void seedSparks(uint32_t seed) {
  uint32_t st = seed * 2654435761u + 0x9E3779B9u;
  auto rnd = [&st]() {
    st ^= st << 13;
    st ^= st >> 17;
    st ^= st << 5;
    return (float)(st >> 8) / 16777216.0f;
  };
  for (uint32_t i = 0; i < MOTION_CLEARED_SPARK_COUNT; i++) {
    Spark &k = sparks[i];
    const float ang = rnd() * 2 * (float)M_PI;
    const float d = MOTION_CLEARED_MIN_DISTANCE +
                    rnd() * (float)(MOTION_CLEARED_MAX_DISTANCE - MOTION_CLEARED_MIN_DISTANCE);
    k.ex = cosf(ang) * d * BURST_PT;
    k.ey = (sinf(ang) * d + MOTION_CLEARED_GRAVITY) * BURST_PT;
    const float size = MOTION_CLEARED_MIN_SPARK_SIZE +
                       rnd() * (float)(MOTION_CLEARED_MAX_SPARK_SIZE - MOTION_CLEARED_MIN_SPARK_SIZE);
    k.half = size * BURST_SIZE / 2;
    k.spin = (rnd() * 2 - 1) * MOTION_CLEARED_SPIN_DEGREES * (float)M_PI / 180;
    k.rect = rnd() < 0.5f;
  }
  sparksFor = seed;
}

static void drawBurst(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!faceCelebrating(ui, ms) || (int32_t)(ms - ui.clearedAt) < 0) return;
  const uint32_t el = ms - ui.clearedAt;
  if (sparksFor != ui.clearedAt) seedSparks(ui.clearedAt);
  uint16_t *fb = gfx->fb();

  // The ring: 0.2 -> corePeakScale of coreDiameter, coreOpacity -> 0, ease-out.
  if (el < MOTION_CLEARED_CORE_POP_MS) {
    const float p = (float)el / MOTION_CLEARED_CORE_POP_MS;
    const float out = 1 - (1 - p) * (1 - p);
    const float scale = 0.2f + (MOTION_CLEARED_CORE_PEAK_SCALE - 0.2f) * out;
    const float al0 = MOTION_CLEARED_CORE_OPACITY * (1 - out);
    // strokeBorder: the 4 pt line sits inside the frame, and scales with it.
    const float outer = MOTION_CLEARED_CORE_DIAMETER / 2.0f * BURST_PT * scale;
    const float w = 4 * BURST_PT * scale;
    const float mid = outer - w / 2, hw = w / 2;
    const int16_t reach = (int16_t)(outer + 2);
    const float in2 = fmaxf(0, mid - hw - 1.5f), out2 = mid + hw + 1.5f;
    for (int16_t y = CY - reach; y <= CY + reach; y++) {
      if (y < 0 || y >= SCR_H) continue;
      const float dy = y + 0.5f - CY;
      for (int16_t x = CX - reach; x <= CX + reach; x++) {
        if (x < 0 || x >= SCR_W) continue;
        const float dx = x + 0.5f - CX;
        const float d2 = dx * dx + dy * dy;
        if (d2 < in2 * in2 || d2 > out2 * out2) continue;
        const float al = fminf(1, fmaxf(0, hw + 0.5f - fabsf(sqrtf(d2) - mid))) * al0;
        if (al <= 0) continue;
        uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
        dst = blend565(dst, s.accent, (uint8_t)(al * 255));
      }
    }
  }

  // The sparks: center -> end, spin, opacity 1 -> 0, all ease-out over travelMs.
  if (el >= MOTION_CLEARED_TRAVEL_MS) return;
  const float p = (float)el / MOTION_CLEARED_TRAVEL_MS;
  const float out = 1 - (1 - p) * (1 - p);
  const uint8_t a = (uint8_t)((1 - out) * 255);
  if (!a) return;
  for (uint32_t i = 0; i < MOTION_CLEARED_SPARK_COUNT; i++) {
    const Spark &k = sparks[i];
    const float sx = CX + k.ex * out, sy = CY + k.ey * out;
    const float h = k.half;
    const int16_t reach = (int16_t)(h * 1.42f + 2);
    if (sx + reach < 0 || sx - reach >= SCR_W || sy + reach < 0 || sy - reach >= SCR_H) continue;
    const float rot = k.spin * out, c = cosf(rot), sn = sinf(rot);
    const float cr = fminf(h, 1.5f * BURST_SIZE);  // cornerRadius 1.5 pt
    for (int16_t y = (int16_t)sy - reach; y <= (int16_t)sy + reach; y++) {
      if (y < 0 || y >= SCR_H) continue;
      for (int16_t x = (int16_t)sx - reach; x <= (int16_t)sx + reach; x++) {
        if (x < 0 || x >= SCR_W) continue;
        const float dx = x + 0.5f - sx, dy = y + 0.5f - sy;
        float sd;
        if (k.rect) {
          const float qx = fabsf(dx * c + dy * sn) - (h - cr), qy = fabsf(-dx * sn + dy * c) - (h - cr);
          sd = hypotf(fmaxf(qx, 0), fmaxf(qy, 0)) + fminf(fmaxf(qx, qy), 0) - cr;
        } else {
          sd = hypotf(dx, dy) - h;
        }
        const float cov = fminf(1, fmaxf(0, 0.5f - sd));
        if (cov <= 0) continue;
        uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
        dst = blend565(dst, s.accent, (uint8_t)(cov * a));
      }
    }
  }
}

static void drawCentered(const char *title, const char *l1, const char *l2, const char *big,
                         const char *foot, uint16_t bigCol) {
  int16_t y = CY - 90;
  txtCenter(inter_title, title, CX, y, INK);
  y += 40;
  if (l1 && l1[0]) { txtCenter(inter_body, l1, CX, y, MUTED); y += 26; }
  if (l2 && l2[0]) { txtCenter(inter_body, l2, CX, y, MUTED); y += 26; }
  if (big && big[0]) { txtCenter(inter_code, big, CX, y + 46, bigCol); y += 70; }
  if (foot && foot[0]) txtWrapped(inter_small, foot, CX - 140, y + 26, 280, 18, HINT, 3, true);
}

// Sign-in screen with the server-rendered QR matrix (POST /v1/auth/device/start
// -> qr.{size,modules}) on a crisp dark-on-white rounded card + fallback code.
static void drawPairing(const Snapshot &s) {
  if (s.pairQrSize < 21 || s.pairQrSize > 41) {
    drawCentered("Sign in", "In Septena, open Settings,", "then Approve a sign-in:", s.pairCode,
                 "The code changes every ten minutes.", INK);
    return;
  }
  const uint8_t qsz = s.pairQrSize;
  const uint8_t quiet = 4;
  const int16_t totalMod = qsz + quiet * 2;
  const int16_t cell = 224 / totalMod;  // 6 px for 29x29 QR -> 222x222 card
  const int16_t side = totalMod * cell;
  const int16_t x0 = CX - side / 2;
  const int16_t y0 = CY - 12 - side / 2;

  // 1. Crisp white rounded card (always dark-on-white so every camera reads it).
  uint16_t *fb = gfx->fb();
  const float cardCx = (float)x0 + side * 0.5f;
  const float cardCy = (float)y0 + side * 0.5f;
  const float hs = side * 0.5f;
  const float cr = 16.0f;
  for (int16_t y = y0 - 1; y <= y0 + side + 1; y++) {
    if (y < 0 || y >= SCR_H) continue;
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    const float qy = fabsf((y + 0.5f) - cardCy) - (hs - cr);
    for (int16_t x = x0 - 1; x <= x0 + side + 1; x++) {
      if (x < 0 || x >= SCR_W) continue;
      const float qx = fabsf((x + 0.5f) - cardCx) - (hs - cr);
      const float d = (qx > 0.0f && qy > 0.0f) ? (sqrtf(qx * qx + qy * qy) - cr)
                                                : ((qx > qy ? qx : qy) - cr);
      const float al = fminf(1.0f, fmaxf(0.0f, 0.5f - d));
      if (al <= 0.0f) continue;
      row[x] = blend565(row[x], 0xFFFF, al >= 1.0f ? 255 : (uint8_t)(al * 255.0f));
    }
  }

  // 2. Sharp black QR modules inside the 4-module quiet zone.
  const int16_t qx0 = x0 + quiet * cell;
  const int16_t qy0 = y0 + quiet * cell;
  for (uint8_t r = 0; r < qsz; r++) {
    for (uint8_t c = 0; c < qsz; c++) {
      const size_t idx = (size_t)r * qsz + c;
      if (!(s.pairQrBits[idx >> 3] & (1u << (idx & 7)))) continue;
      const int16_t px0 = qx0 + c * cell;
      const int16_t py0 = qy0 + r * cell;
      for (int16_t dy = 0; dy < cell; dy++) {
        uint16_t *row = fb + (uint32_t)(py0 + dy) * SCR_W;
        for (int16_t dx = 0; dx < cell; dx++) row[px0 + dx] = BLACK;
      }
    }
  }

  txtCenter(inter_title, "Sign in", CX, CY - 146, INK);
  char formatted[20];
  if (strlen(s.pairCode) == 8 && !strchr(s.pairCode, '-')) {
    snprintf(formatted, sizeof(formatted), "%.4s-%.4s", s.pairCode, s.pairCode + 4);
  } else {
    strlcpy(formatted, s.pairCode, sizeof(formatted));
  }
  txtCenter(inter_title, formatted, CX, CY + 132, INK, 2);
  txtCenter(inter_small, "Scan in Septena  \xE2\x80\xA2  Settings", CX, CY + 160, HINT, 1);
}

// Helper: paint an anti-aliased rounded-cap segment onto the framebuffer.
static void drawCapsule(float ax, float ay, float bx, float by, float rad, uint16_t col) {
  uint16_t *fb = gfx->fb();
  const int16_t x0 = (int16_t)fmaxf(0.0f, floorf(fminf(ax, bx) - rad - 2.0f));
  const int16_t x1 = (int16_t)fminf((float)(SCR_W - 1), ceilf(fmaxf(ax, bx) + rad + 2.0f));
  const int16_t y0 = (int16_t)fmaxf(0.0f, floorf(fminf(ay, by) - rad - 2.0f));
  const int16_t y1 = (int16_t)fminf((float)(SCR_H - 1), ceilf(fmaxf(ay, by) + rad + 2.0f));
  for (int16_t y = y0; y <= y1; y++) {
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    for (int16_t x = x0; x <= x1; x++) {
      const float d = distSeg(x + 0.5f, y + 0.5f, ax, ay, bx, by);
      const float al = fminf(1.0f, fmaxf(0.0f, rad + 0.5f - d));
      if (al <= 0.0f) continue;
      row[x] = blend565(row[x], col, al >= 1.0f ? 255 : (uint8_t)(al * 255.0f));
    }
  }
}

// Helper: paint a 4x4 supersampled 4-vertex polygon with subtle top-lit bevel shading (north pointer chevron).
static void drawShadedChevron4x(const float vx[4], const float vy[4], uint16_t baseCol, float cvTop, float cvH) {
  float minX = vx[0], maxX = vx[0], minY = vy[0], maxY = vy[0];
  for (uint8_t i = 1; i < 4; i++) {
    if (vx[i] < minX) minX = vx[i];
    if (vx[i] > maxX) maxX = vx[i];
    if (vy[i] < minY) minY = vy[i];
    if (vy[i] > maxY) maxY = vy[i];
  }
  uint16_t *fb = gfx->fb();
  const int16_t x0 = (int16_t)fmaxf(0.0f, floorf(minX - 1));
  const int16_t x1 = (int16_t)fminf((float)(SCR_W - 1), ceilf(maxX + 1));
  const int16_t y0 = (int16_t)fmaxf(0.0f, floorf(minY - 1));
  const int16_t y1 = (int16_t)fminf((float)(SCR_H - 1), ceilf(maxY + 1));
  for (int16_t y = y0; y <= y1; y++) {
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    const float py = y + 0.5f;
    const float v = fminf(1.0f, fmaxf(0.0f, (py - cvTop) / cvH));
    for (int16_t x = x0; x <= x1; x++) {
      uint8_t hits = 0;
      for (uint8_t sy = 0; sy < 4; sy++)
        for (uint8_t sx = 0; sx < 4; sx++) {
          const float px0 = x + (sx + 0.5f) * 0.25f;
          const float py0 = y + (sy + 0.5f) * 0.25f;
          bool in = false;
          for (uint8_t i = 0, j = 3; i < 4; j = i++) {
            if (((vy[i] > py0) != (vy[j] > py0)) &&
                (px0 < (vx[j] - vx[i]) * (py0 - vy[i]) / (vy[j] - vy[i]) + vx[i]))
              in = !in;
          }
          if (in) hits++;
        }
      if (!hits) continue;
      const float px = x + 0.5f;
      const float facet = fminf(1.0f, fmaxf(0.0f, (px - (CX - 2.0f)) / 4.0f));
      const float dTop = fminf(distSeg(px, py, vx[0], vy[0], vx[1], vy[1]),
                               distSeg(px, py, vx[0], vy[0], vx[3], vy[3]));
      float keep = (255.0f - v * 56.0f) * (1.0f - 0.07f * facet);
      uint16_t col = blend565(BLACK, baseCol, (uint8_t)keep);
      if (facet < 1.0f) col = blend565(col, INK, (uint8_t)(13.0f * (1.0f - facet)));
      if (dTop < 2.5f) {
        const float edge = 1.0f - dTop / 2.5f;
        col = blend565(col, INK, (uint8_t)(edge * 50.0f));
      }
      row[x] = blend565(row[x], col, hits >= 16 ? 255 : (uint8_t)(hits * 16));
    }
  }
}

// Helper: single unified SDF pass for the rounded checkmark with subtle overhead lighting.
static void drawShadedCheck(float x0, float y0, float x1, float y1, float x2, float y2, float rad, uint16_t baseCol) {
  auto closestSeg = [](float px, float py, float ax, float ay, float bx, float by, float &cx, float &cy) -> float {
    const float vx = bx - ax, vy = by - ay;
    const float len2 = vx * vx + vy * vy;
    float t = len2 > 0.0f ? ((px - ax) * vx + (py - ay) * vy) / len2 : 0.0f;
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    cx = ax + t * vx;
    cy = ay + t * vy;
    return hypotf(px - cx, py - cy);
  };
  uint16_t *fb = gfx->fb();
  const int16_t bx0 = (int16_t)fmaxf(0.0f, floorf(fminf(fminf(x0, x1), x2) - rad - 2.0f));
  const int16_t bx1 = (int16_t)fminf((float)(SCR_W - 1), ceilf(fmaxf(fmaxf(x0, x1), x2) + rad + 2.0f));
  const int16_t by0 = (int16_t)fmaxf(0.0f, floorf(fminf(fminf(y0, y1), y2) - rad - 2.0f));
  const int16_t by1 = (int16_t)fminf((float)(SCR_H - 1), ceilf(fmaxf(fmaxf(y0, y1), y2) + rad + 2.0f));
  const float topY = y2 - rad;
  const float spanY = fmaxf(1.0f, (y1 + rad) - topY);
  for (int16_t y = by0; y <= by1; y++) {
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    const float py = y + 0.5f;
    const float v = fminf(1.0f, fmaxf(0.0f, (py - topY) / spanY));
    for (int16_t x = bx0; x <= bx1; x++) {
      const float px = x + 0.5f;
      float cx1 = 0.0f, cy1 = 0.0f, cx2 = 0.0f, cy2 = 0.0f;
      const float d1 = closestSeg(px, py, x0, y0, x1, y1, cx1, cy1);
      const float d2 = closestSeg(px, py, x1, y1, x2, y2, cx2, cy2);
      const float d = d1 <= d2 ? d1 : d2;
      const float al = fminf(1.0f, fmaxf(0.0f, rad + 0.5f - d));
      if (al <= 0.0f) continue;
      const float cx = d1 <= d2 ? cx1 : cx2;
      const float cy = d1 <= d2 ? cy1 : cy2;
      const float nx = (px - cx) / rad;
      const float ny = (py - cy) / rad;
      const float nz2 = 1.0f - nx * nx - ny * ny;
      const float nz = nz2 > 0.0f ? sqrtf(nz2) : 0.0f;
      const float lit = nx * (-0.18f) + ny * (-0.78f) + nz * 0.60f;
      float shadeKeep = 255.0f * (1.0f - 0.08f * v);
      if (lit < 0.45f) {
        const float sh = fminf(1.0f, (0.45f - lit) / 0.85f);
        shadeKeep *= (1.0f - 0.22f * sh);
      }
      uint16_t col = blend565(BLACK, baseCol, (uint8_t)shadeKeep);
      if (lit > 0.55f) {
        const float u = fminf(1.0f, (lit - 0.55f) / 0.45f);
        const float hi = u * u * 0.28f;
        col = blend565(col, INK, (uint8_t)(hi * 255.0f));
      }
      row[x] = blend565(row[x], col, al >= 1.0f ? 255 : (uint8_t)(al * 255.0f));
    }
  }
}

// Full-bleed vector Septena dial: the physical circular bezel IS the outer rim
// (no drawn gray ring), pairing 6 major day batons and 14 minor sub-lines with
// subtly top-lit physical shading on the north chevron and center checkmark.
static void drawBoot(const char *status, const char *foot, uint16_t accent, uint32_t ms) {
  const float k = 215.5f / 353.0f;  // maps canonical 353-unit dial rim to RING_OUT (215.5 px)
  const uint16_t dialTickBase = rgb(0x78, 0x75, 0x6E);
  const uint16_t dialTickLit = rgb(0xDC, 0xD9, 0xD2);
  const uint16_t minorBase = rgb(0x2D, 0x2C, 0x29);
  const uint16_t minorLit = rgb(0x52, 0x50, 0x4A);
  const uint16_t brand = accent ? accent : rgb(0x3B, 0x7F, 0xD6);
  const float breath = 0.88f + 0.12f * (0.5f + 0.5f * sinf(ms / 900.0f));
  const uint16_t brandLive = blend565(BLACK, brand, (uint8_t)(breath * 255.0f));

  // 1. Six major day batons (n = 1..6) and fourteen minor sub-lines (2 per 7-day
  //    interval) with a quiet clockwise shimmer tuned for OLED contrast.
  const float phase = fmodf(ms / 2400.0f, 1.0f) * 7.0f;
  for (uint8_t n = 0; n < 7; n++) {
    for (uint8_t k2 = 1; k2 <= 2; k2++) {
      const float pos = (float)n + (float)k2 / 3.0f;
      const float a = 2.0f * (float)M_PI * pos / 7.0f;
      const float sa = sinf(a), ca = cosf(a);
      const float r0 = 194.0f, r1 = 205.0f;
      float d = fabsf(phase - pos);
      if (d > 3.5f) d = 7.0f - d;
      const float glow = d < 1.0f ? (1.0f - d) : 0.0f;
      const uint16_t mcol = blend565(minorBase, minorLit, (uint8_t)(glow * glow * 165.0f));
      drawCapsule(CX + sa * r0, CY - ca * r0, CX + sa * r1, CY - ca * r1, 1.35f, mcol);
    }
  }
  for (uint8_t n = 1; n <= 6; n++) {
    const float a = 2.0f * (float)M_PI * n / 7.0f;
    const float sa = sinf(a), ca = cosf(a);
    const float r0 = 172.0f, r1 = 204.0f;
    float d = fabsf(phase - (float)n);
    if (d > 3.5f) d = 7.0f - d;
    const float glow = d < 1.2f ? (1.0f - d / 1.2f) : 0.0f;
    const uint16_t tcol = blend565(dialTickBase, dialTickLit, (uint8_t)(glow * glow * 220.0f));
    drawCapsule(CX + sa * r0, CY - ca * r0, CX + sa * r1, CY - ca * r1, 3.5f, tcol);
  }

  // 2. Delicate 12 o'clock accent north chevron — catches beat 0 of the 7-beat
  //    clockwise pulse with subtle faceted bevel shading.
  float dn = phase;
  if (dn > 3.5f) dn = 7.0f - dn;
  const float nglow = dn < 1.2f ? (1.0f - dn / 1.2f) : 0.0f;
  const uint16_t northBase = blend565(BLACK, brand, 195);
  const uint16_t northLit = blend565(brand, INK, 95);
  const uint16_t northCol = blend565(northBase, northLit, (uint8_t)(nglow * nglow * 255.0f));
  const float cvTop = CY - 210.0f;
  const float cvW = 19.5f, cvH = 44.0f, cvNotch = 32.0f;
  const float cvx[4] = {CX, CX + cvW, CX, CX - cvW};
  const float cvy[4] = {cvTop, cvTop + cvH, cvTop + cvNotch, cvTop + cvH};
  drawShadedChevron4x(cvx, cvy, northCol, cvTop, cvH);

  // 3. Center checkmark with subtle top-lit rounded volume.
  const float ck = k * 0.74f;
  const float cyOff = (status && status[0]) ? -12.0f : 0.0f;
  const float x0 = CX + (377.0f - 512.0f) * ck, y0 = CY + cyOff + (511.0f - 512.0f) * ck;
  const float x1 = CX + (460.0f - 512.0f) * ck, y1 = CY + cyOff + (597.0f - 512.0f) * ck;
  const float x2 = CX + (639.0f - 512.0f) * ck, y2 = CY + cyOff + (426.0f - 512.0f) * ck;
  const float checkRad = 11.5f;
  drawShadedCheck(x0, y0, x1, y1, x2, y2, checkRad, brandLive);

  // 4. Whisper-quiet status tucked cleanly inside the lower dial cavity.
  if (status && status[0]) txtCenter(inter_body, status, CX, CY + 102, rgb(0x52, 0x50, 0x4B));
  if (foot && foot[0]) txtCenter(inter_small, foot, CX, CY + 126, rgb(0x38, 0x37, 0x34), 1);
}

bool faceMoving(const UiState &ui, uint32_t ms) {
  return faceCelebrating(ui, ms) || faceGhosting(ui, ms) || faceLettingGo(ui, ms) || faceAdding(ui, ms) ||
         (ui.countStepAt && ms >= ui.countStepAt && ms - ui.countStepAt < COUNT_STEP_MS) ||
         whisperFading(ui, ms) || faceCard(ui) || (ui.doPulseAt && ms - ui.doPulseAt < 1150) ||
         (ui.growAt && ms - ui.growAt < GROW_MS + 100) || (ui.fillAt && ms - ui.fillAt < FILL_MS + 100) ||
         stamping(ui, ms);
}

static const uint32_t SOFT_MS = 180;
static void softenMiddle(const Snapshot &s, const UiState &ui, uint32_t ms) {
  const uint8_t kind = ui.view != VIEW_TODAY    ? 1 + ui.view
                       : faceCard(ui)           ? 10
                       : ui.sel >= 0            ? 11
                       : s.doing.active         ? (ui.doMenu ? 16 : 15)
                       : faceGhosting(ui, ms)   ? 12
                       : faceLettingGo(ui, ms)  ? 14
                       : faceAdding(ui, ms)     ? 13
                       : faceWhispering(ui, ms) ? 17 : 0;
  static uint8_t last = 0;
  static uint32_t at = 0;
  if (kind != last) { last = kind; at = ms ? ms : 1; }
  // Witness moments and ambient whispers run their own spring & cross-fade curves.
  if (kind == 12 || kind == 13 || kind == 14 || kind == 17) return;
  // The day-cleared burst starts the moment a witness card ends: never dim it.
  if (faceCelebrating(ui, ms)) return;
  if (!at || ms - at >= SOFT_MS) return;
  const uint8_t keep = (uint8_t)(255 * (ms - at) / SOFT_MS);
  uint16_t *fb = gfx->fb();
  const int16_t r = (ui.view == VIEW_REVIEW) ? ((int16_t)THIN_IN - 4) : ((int16_t)PROG_IN - 4);
  for (int16_t y = CY - r; y <= CY + r; y++) {
    const int16_t half = (int16_t)sqrtf((float)r * r - (y - CY) * (y - CY));
    uint16_t *row = fb + (uint32_t)y * SCR_W;
    for (int16_t x = CX - half; x <= CX + half; x++) if (row[x]) row[x] = blend565(BLACK, row[x], keep);
  }
}

void faceDraw(const Snapshot &s, const UiState &ui, uint32_t ms) {
  gfx->clear(BLACK);
  switch (s.state) {
    case NET_SETUP:
      drawCentered("Wi-Fi setup", "On your phone, join", s.setupAp, s.setupPass,
                   s.setupNote[0] ? s.setupNote : "That is the hotspot password. A page opens to pick your network.",
                   INK);
      return;
    case NET_PAIRING:
      if (!s.pairCode[0]) { drawBoot("Getting a sign-in code", "", s.accent, ms); return; }
      drawPairing(s);
      return;
    case NET_CONNECTING:
      drawBoot("Joining Wi-Fi", "Hold BOOT 5 s for setup", s.accent, ms);
      return;
    case NET_NO_TIME:
      drawBoot("Setting the clock", "", s.accent, ms);
      return;
    default:
      break;
  }
  if (!s.fetchedMs) { drawBoot(s.state == NET_OFFLINE ? "Offline" : "Loading Today", "", s.accent, ms); return; }
  switch (ui.view) {
    case VIEW_REVIEW: drawReview(s, ui, ms); break;
    default:
      if (ui.sel >= 0 && ui.sel < s.count) drawTask(s, ui, ms);
      else drawHome(s, ui, ms);
      drawBurst(s, ui, ms);
  }
  softenMiddle(s, ui, ms);
}
