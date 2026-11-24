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

static constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
static const uint16_t BLACK = 0;
static const uint16_t INK = rgb(0xF4, 0xF3, 0xEF);
static const uint16_t MUTED = rgb(0x9A, 0x96, 0x8F);
static const uint16_t FAINT = rgb(0x5E, 0x5C, 0x58);
static const uint16_t OPEN = rgb(0x4A, 0x49, 0x46);
static const uint16_t TRACK = rgb(0x2A, 0x2A, 0x28);
static const uint16_t STUCK = rgb(0xE0, 0xA3, 0x3A);
static const uint16_t ACCENT = rgb(0xF0, 0x7A, 0x52);
static const uint16_t DONE = rgb(0x47, 0xB8, 0x84);

static const int16_t CX = SCR_W / 2, CY = SCR_H / 2;
// Bands, in px from the center.
static const float RING_IN = 185, RING_OUT = 215;     // the task ring
static const float HOLLOW = 3.2f;                      // Inbox outline width
static const float SEL_IN = 221, SEL_OUT = 226;       // selection mark
static const float PROG_IN = 150, PROG_OUT = 156;     // hold-to-complete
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

static bool sameGroup(const OrbTask &a, const OrbTask &b) {
  return a.inbox == b.inbox && (a.inbox || strcmp(a.area, b.area) == 0);
}

// Segment start/end as fractions of a turn from the top. Groups (Inbox, then
// each area) get a wider gap between them.
static void layout(const Snapshot &s, float *a0, float *a1) {
  const uint8_t n = s.count;
  if (!n) return;
  uint8_t groups = 0;
  for (uint8_t i = 0; i < n; i++)
    if (i == 0 || !sameGroup(s.tasks[i], s.tasks[i - 1])) groups++;
  const float big = groups > 1 ? fminf(0.018f, 0.25f / groups) : 0;
  const float small = n > 24 ? 0.0022f : 0.006f;
  const float span = (1.0f - (groups > 1 ? groups * big : 0) - n * small) / n;
  float a = groups > 1 ? big / 2 : 0;
  for (uint8_t i = 0; i < n; i++) {
    if (i > 0 && !sameGroup(s.tasks[i], s.tasks[i - 1])) a += big;
    a += small / 2;
    a0[i] = a;
    a1[i] = a + span;
    a += span + small / 2;
  }
}

static void buildSegments(const Snapshot &s) {
  if (segSeq == s.seq) return;
  segSeq = s.seq;
  memset(segAt, -1, sizeof(segAt));
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(s, a0, a1);
  for (uint8_t i = 0; i < s.count; i++) {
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
bool faceInCenter(int16_t x, int16_t y) { return faceRadius(x, y) < RING_IN - 30; }

int16_t faceSegmentAt(const Snapshot &s, int16_t x, int16_t y) {
  if (!s.count) return -1;
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(s, a0, a1);
  const float t = angleOf(x - CX, y - CY) / 65536.0f;
  int16_t best = -1;
  float bestD = 2;
  for (uint8_t i = 0; i < s.count; i++) {
    float d = fabsf(t - (a0[i] + a1[i]) / 2);
    if (d > 0.5f) d = 1 - d;
    if (d < bestD) { bestD = d; best = i; }
  }
  return best;
}

// ---------------- Drawing ----------------

static inline uint8_t edgeAlpha(float r, float in, float out) {
  const float a = fminf(r - in, out - r) + 0.5f;
  if (a <= 0) return 0;
  if (a >= 1) return 255;
  return (uint8_t)(a * 255);
}

static uint16_t segColor(const OrbTask &t) {
  if (t.done) return INK;
  if (t.review) return ACCENT;
  if (t.inbox) return MUTED;
  return t.days >= 7 ? STUCK : OPEN;
}

static void drawRing(const Snapshot &s, const UiState &ui, bool showProgress, uint32_t ms) {
  if (!px) return;
  buildSegments(s);
  uint16_t *fb = gfx->fb();
  const bool dim = ui.screen == SCREEN_TASK;
  uint16_t colors[MAX_TASKS];
  for (uint8_t i = 0; i < s.count; i++) {
    uint16_t c = segColor(s.tasks[i]);
    if (s.tasks[i].review && !s.tasks[i].done) {
      // Review breathes, slowly.
      const float p = 0.6f + 0.4f * (0.5f + 0.5f * sinf(ms / 600.0f));
      c = blend565(BLACK, c, (uint8_t)(p * 255));
    }
    if (dim && i != ui.sel) c = blend565(BLACK, c, 90);
    colors[i] = c;
  }
  const uint16_t progAng = (uint16_t)(fminf(ui.hold, 0.9999f) * 65536.0f);
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r >= RING_IN - 1 && r <= RING_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= s.count) continue;
      uint8_t a = edgeAlpha(r, RING_IN, RING_OUT);
      const OrbTask &t = s.tasks[seg];
      if (t.inbox && !t.done && !t.review) {
        // Hollow: only the two edges.
        const uint8_t inner = edgeAlpha(r, RING_IN, RING_IN + HOLLOW);
        const uint8_t outer = edgeAlpha(r, RING_OUT - HOLLOW, RING_OUT);
        a = inner > outer ? inner : outer;
      }
      if (a) fb[p.idx] = blend565(fb[p.idx], colors[seg], a);
    } else if (r >= SEL_IN - 1 && r <= SEL_OUT + 1) {
      if (ui.sel < 0 || ui.screen != SCREEN_TASK) continue;
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg != ui.sel) continue;
      const uint8_t a = edgeAlpha(r, SEL_IN, SEL_OUT);
      if (a) fb[p.idx] = blend565(fb[p.idx], INK, a);
    } else if (showProgress && r >= PROG_IN - 1 && r <= PROG_OUT + 1) {
      const uint8_t a = edgeAlpha(r, PROG_IN, PROG_OUT);
      if (!a) continue;
      const uint16_t c = (ui.hold > 0 && p.ang <= progAng) ? DONE : TRACK;
      fb[p.idx] = blend565(fb[p.idx], c, a);
    }
  }
}

// The width a line may use at this baseline: the chord of a circle a little
// inside the ring.
static int16_t innerChord(int16_t baseline, int16_t *xLeft) {
  const float r = RING_IN - 34;
  const float dy = fabsf(baseline - 8 - CY);
  const float half = dy < r ? sqrtf(r * r - dy * dy) : 0;
  *xLeft = (int16_t)(CX - half);
  return (int16_t)(2 * half);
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

static void drawStatusLine(const Snapshot &s, uint32_t ms) {
  char line[72] = "";
  uint16_t col = FAINT;
  if (s.error[0] && ms - s.errorMs < 6000) { strlcpy(line, s.error, sizeof(line)); col = ACCENT; }
  else if (s.state == NET_OFFLINE) strlcpy(line, "Offline", sizeof(line));
  else if (s.fetching && !s.fetchedMs) strlcpy(line, "Loading Today", sizeof(line));
  if (line[0]) txtCenter(inter_small, line, CX, CY + 128, col, 1);
}

static void drawHome(const Snapshot &s, const UiState &ui, uint32_t ms) {
  drawRing(s, ui, false, ms);
  char clock[8];
  clockText(clock, sizeof(clock));
  txtCenter(inter_small, clock, CX, CY - 110, MUTED, 1);
  if (!s.fetchedMs) {
    txtCenter(inter_title, "Septena", CX, CY + 10, INK);
    drawStatusLine(s, ms);
    return;
  }
  uint8_t open = 0, stuck = 0, review = 0;
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    if (t.done) continue;
    open++;
    if (t.days >= 7) stuck++;
    if (t.review) review++;
  }
  if (!s.count || !open) {
    txtCenter(inter_title, "Today is clear", CX, CY + 10, INK);
    drawStatusLine(s, ms);
    return;
  }
  char num[8];
  snprintf(num, sizeof(num), "%u", open);
  txtCenter(inter_big, num, CX, CY + 12, INK);
  char sub[40];
  snprintf(sub, sizeof(sub), "of %u left today", s.count);
  txtCenter(inter_body, sub, CX, CY + 48, MUTED);
  char note[40] = "";
  uint16_t col = MUTED;
  if (review) { snprintf(note, sizeof(note), "%u to review", review); col = ACCENT; }
  else if (stuck) { snprintf(note, sizeof(note), "%u stuck 7+ days", stuck); col = STUCK; }
  if (note[0]) txtCenter(inter_body, note, CX, CY + 92, col);
  drawStatusLine(s, ms);
}

static void drawTask(const Snapshot &s, const UiState &ui, uint32_t ms) {
  const OrbTask &t = s.tasks[ui.sel];
  const bool canComplete = !t.done && !t.review;
  drawRing(s, ui, canComplete, ms);

  char label[48];
  upper(t.inbox ? "Inbox" : t.area, label, sizeof(label));
  txtCenter(inter_small, label, CX, CY - 92, MUTED, 2);

  // Title: up to three lines, centered in the circle's chord.
  int16_t lines = 0;
  for (const char *p = t.title; *p && lines < 3; lines++) {
    const char *next;
    int16_t xl;
    const int16_t w = innerChord(CY - 40 + lines * 36, &xl);
    if (!txtFitLine(inter_title, p, w, &next)) break;
    p = next;
  }
  const int16_t top = CY - 40 - (lines > 1 ? (lines - 1) * 18 : 0) + 18;
  txtWrappedFn(inter_title, t.title, innerChord, top, 36, t.done ? MUTED : INK, 3);

  char meta[40] = "";
  uint16_t mcol = MUTED;
  if (t.done) { strlcpy(meta, "Done", sizeof(meta)); mcol = DONE; }
  else if (t.review) { strlcpy(meta, "Ready for review", sizeof(meta)); mcol = ACCENT; }
  else if (t.days >= 1) {
    snprintf(meta, sizeof(meta), "On Today %u day%s", t.days, t.days == 1 ? "" : "s");
    if (t.days >= 7) mcol = STUCK;
  } else if (t.deadline[0]) snprintf(meta, sizeof(meta), "Due %s", t.deadline);
  if (meta[0]) txtCenter(inter_body, meta, CX, CY + 78, mcol);

  const char *hint = t.review ? "Accept it in Septena"
                   : t.done   ? ""
                   : ui.hold > 0 ? "Keep holding" : "Hold to complete";
  if (hint[0]) txtCenter(inter_small, hint, CX, CY + 110, ui.hold > 0 ? DONE : FAINT, 1);
}

static void drawCentered(const char *title, const char *l1, const char *l2, const char *big,
                         const char *foot, uint16_t bigCol) {
  int16_t y = CY - 90;
  txtCenter(inter_title, title, CX, y, INK);
  y += 40;
  if (l1 && l1[0]) { txtCenter(inter_body, l1, CX, y, MUTED); y += 26; }
  if (l2 && l2[0]) { txtCenter(inter_body, l2, CX, y, MUTED); y += 26; }
  if (big && big[0]) { txtCenter(inter_code, big, CX, y + 46, bigCol); y += 70; }
  if (foot && foot[0]) txtWrapped(inter_small, foot, CX - 140, y + 26, 280, 18, FAINT, 3, true);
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
      if (!s.pairCode[0]) { drawCentered("Septena", "Getting a sign-in code", "", "", "", INK); return; }
      drawCentered("Sign in", "In Septena, open Settings,", "then Approve a sign-in:", s.pairCode,
                   "The code changes every ten minutes.", INK);
      return;
    case NET_CONNECTING:
      drawCentered("Septena", "Joining Wi-Fi", "", "", "Hold BOOT for Wi-Fi setup.", INK);
      return;
    case NET_NO_TIME:
      drawCentered("Septena", "Setting the clock", "", "", "", INK);
      return;
    default:
      break;
  }
  if (ui.screen == SCREEN_TASK && ui.sel >= 0 && ui.sel < s.count) drawTask(s, ui, ms);
  else drawHome(s, ui, ms);
}
