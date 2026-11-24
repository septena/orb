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
#include "icon.h"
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
// Semantic colors, from the registry's DESIGN_TOKENS (dark appearance):
// overdueRed = systemRed, todayAccent for due today, systemYellow for starred.
static const uint16_t OVERDUE = rgb(0xFF, 0x45, 0x3A);
static const uint16_t DUE_TODAY = rgb(0xF5, 0xC7, 0x21);
static const uint16_t STARRED = rgb(0xFF, 0xD6, 0x0A);

static const int16_t CX = SCR_W / 2, CY = SCR_H / 2;
// Bands, in px from the center.
static const float RING_IN = 185, RING_OUT = 215;     // the task ring
static const float HOLLOW = 3.0f;                      // open-task outline width
static const float SEL_IN = 221, SEL_OUT = 226;       // selection mark
static const float MARK_R = (RING_IN + RING_OUT) / 2, MARK_DOT = 4.5f;  // marks sit on the segment
static const float PROG_IN = 150, PROG_OUT = 156;     // hold-to-complete
static const float BAND_IN = PROG_IN - 2, BAND_OUT = SEL_OUT + 2;

enum Mark : uint8_t { MARK_NONE = 0, MARK_STARRED, MARK_DUE, MARK_OVERDUE };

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

// Equal slots with equal gaps, starting at the top.
static void layout(const Snapshot &s, float *a0, float *a1) {
  const uint8_t n = s.count;
  if (!n) return;
  const float gap = n > 24 ? 0.004f : 0.008f;
  const float span = 1.0f / n - gap;
  for (uint8_t i = 0; i < n; i++) {
    a0[i] = i * (1.0f / n) + gap / 2;
    a1[i] = a0[i] + span;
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

// An advent calendar: an open task is an empty outline, a done task is a
// filled slot in the user's accent. The outline says what kind of open:
// accent for a filed task, grey for the Inbox, amber when stuck 7+ days.
// Review is a white fill, breathing, because it waits for the user.
static uint16_t segColor(const Snapshot &s, const OrbTask &t) {
  if (t.done) return s.accent;
  if (t.review) return INK;
  if (t.inbox) return MUTED;
  if (t.days >= 7) return STUCK;
  return s.accent;
}

static bool segHollow(const OrbTask &t) { return !t.done && !t.review; }

static Mark markOf(const Snapshot &s, const OrbTask &t) {
  if (t.done) return MARK_NONE;
  if (t.deadline[0] && s.today[0]) {
    const int c = strcmp(t.deadline, s.today);
    if (c < 0) return MARK_OVERDUE;
    if (c == 0) return MARK_DUE;
  }
  return t.starred ? MARK_STARRED : MARK_NONE;
}

static uint16_t markColor(Mark m) {
  return m == MARK_OVERDUE ? OVERDUE : m == MARK_DUE ? DUE_TODAY : STARRED;
}

// A five-point star (outer radius r), point up, anti-aliased by 4x4
// supersampling. Ray casting against its ten-corner outline.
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

static void drawRing(const Snapshot &s, const UiState &ui, bool showProgress, uint32_t ms) {
  if (!px) return;
  buildSegments(s);
  uint16_t *fb = gfx->fb();
  const bool dim = ui.screen == SCREEN_TASK;
  uint16_t colors[MAX_TASKS];
  for (uint8_t i = 0; i < s.count; i++) {
    uint16_t c = segColor(s, s.tasks[i]);
    if (s.tasks[i].review && !s.tasks[i].done) {
      // Review breathes, slowly.
      const float p = 0.6f + 0.4f * (0.5f + 0.5f * sinf(ms / 600.0f));
      c = blend565(BLACK, c, (uint8_t)(p * 200));
    }
    if (dim && i != ui.sel) c = blend565(BLACK, c, 90);
    colors[i] = c;
  }
  const uint16_t progAng = (uint16_t)(fminf(ui.hold, 0.9999f) * 65536.0f);
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(s, a0, a1);
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r >= RING_IN - 1 && r <= RING_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= s.count) continue;
      // Distance in px from the segment's two radial sides, along the arc.
      const float turn = p.ang / 65536.0f;
      const float arc = 2 * (float)M_PI * r;
      const float dS = (turn - a0[seg]) * arc, dE = (a1[seg] - turn) * arc;
      const uint8_t aR = edgeAlpha(r, RING_IN, RING_OUT);
      const uint8_t aA = edgeAlpha(dS < dE ? dS : dE, 0, 1e6f);
      uint8_t a = aR < aA ? aR : aA;
      const OrbTask &t = s.tasks[seg];
      if (segHollow(t)) {
        // An open task is an empty box: all four sides, like a checkbox.
        uint8_t o = edgeAlpha(r, RING_IN, RING_IN + HOLLOW);
        const uint8_t o2 = edgeAlpha(r, RING_OUT - HOLLOW, RING_OUT);
        const uint8_t o3 = edgeAlpha(dS, 0, HOLLOW);
        const uint8_t o4 = edgeAlpha(dE, 0, HOLLOW);
        if (o2 > o) o = o2;
        if (o3 > o) o = o3;
        if (o4 > o) o = o4;
        if (o < a) a = o;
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
      const uint16_t c = (ui.hold > 0 && p.ang <= progAng) ? s.accent : TRACK;
      fb[p.idx] = blend565(fb[p.idx], c, a);
    }
  }
  // A mark on the segment itself: a star for starred, a dot for overdue or
  // due today, in the urgency color, over a black halo so it reads on any fill.
  for (uint8_t i = 0; i < s.count; i++) {
    const Mark m = markOf(s, s.tasks[i]);
    if (m == MARK_NONE) continue;
    uint16_t c = markColor(m);
    if (dim && i != ui.sel) c = blend565(BLACK, c, 110);
    const float t = (a0[i] + a1[i]) / 2 * 2 * (float)M_PI;
    const float mx = CX + sinf(t) * MARK_R, my = CY - cosf(t) * MARK_R;
    // A starred task gets a star, in its urgency color; others a dot.
    if (s.tasks[i].starred) {
      drawStar(mx, my, 11.5f, BLACK);
      drawStar(mx, my, 9.0f, c);
      continue;
    }
    for (uint8_t pass = 0; pass < 2; pass++) {
      const float rad = pass ? MARK_DOT : MARK_DOT + 2.2f;
      const uint16_t col = pass ? c : BLACK;
      for (int16_t y = (int16_t)(my - 8); y <= (int16_t)(my + 8); y++)
        for (int16_t x = (int16_t)(mx - 8); x <= (int16_t)(mx + 8); x++) {
          const float al = rad + 0.5f - hypotf(x + 0.5f - mx, y + 0.5f - my);
          if (al <= 0) continue;
          uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
          dst = blend565(dst, col, al >= 1 ? 255 : (uint8_t)(al * 255));
        }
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

static void drawStatusLine(const Snapshot &s, const UiState &ui, uint32_t ms) {
  char line[72] = "";
  uint16_t col = FAINT;
  if (s.error[0] && ms - s.errorMs < 6000) { strlcpy(line, s.error, sizeof(line)); col = OVERDUE; }
  else if (ui.refreshAt && ms - ui.refreshAt < 1500) { strlcpy(line, "Refreshing", sizeof(line)); col = MUTED; }
  else if (s.state == NET_OFFLINE) strlcpy(line, "Offline", sizeof(line));
  else if (s.fetching && !s.fetchedMs) strlcpy(line, "Loading Today", sizeof(line));
  if (line[0]) txtCenter(inter_small, line, CX, CY + 152, col, 1);
}

static void drawHome(const Snapshot &s, const UiState &ui, uint32_t ms) {
  drawRing(s, ui, false, ms);
  char clock[8];
  clockText(clock, sizeof(clock));
  txtCenter(inter_clock, clock, CX, CY - 92, INK);
  if (!s.fetchedMs) {
    txtCenter(inter_title, "Septena", CX, CY + 30, MUTED);
    drawStatusLine(s, ui, ms);
    return;
  }
  uint8_t open = 0, stuck = 0, review = 0, overdue = 0, due = 0;
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    if (t.done) continue;
    open++;
    if (t.days >= 7) stuck++;
    if (t.review) review++;
    const Mark m = markOf(s, t);
    if (m == MARK_OVERDUE) overdue++;
    if (m == MARK_DUE) due++;
  }
  if (!s.count || !open) {
    txtCenter(inter_title, "Today is clear", CX, CY + 30, s.accent);
    drawStatusLine(s, ui, ms);
    return;
  }
  char num[8];
  snprintf(num, sizeof(num), "%u", open);
  txtCenter(inter_big, num, CX, CY + 26, INK);
  char sub[40];
  snprintf(sub, sizeof(sub), "of %u", s.count);
  txtCenter(inter_title, sub, CX, CY + 64, MUTED);
  txtCenter(inter_title, "today", CX, CY + 96, MUTED);
  // One line of what needs attention, most urgent first.
  char note[48] = "";
  uint16_t col = MUTED;
  if (overdue && due) { snprintf(note, sizeof(note), "%u overdue, %u due today", overdue, due); col = OVERDUE; }
  else if (overdue) { snprintf(note, sizeof(note), "%u overdue", overdue); col = OVERDUE; }
  else if (due) { snprintf(note, sizeof(note), "%u due today", due); col = DUE_TODAY; }
  else if (review) { snprintf(note, sizeof(note), "%u to review", review); col = INK; }
  else if (stuck) { snprintf(note, sizeof(note), "%u stuck 7+ days", stuck); col = STUCK; }
  if (note[0]) txtCenter(inter_body, note, CX, CY + 128, col);
  drawStatusLine(s, ui, ms);
}

static const char *MONTHS[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                               "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
// "2026-12-21" -> "21 Dec".
static void shortDate(const char *ymd, char *out, size_t cap) {
  int y, m, d;
  if (sscanf(ymd, "%d-%d-%d", &y, &m, &d) == 3 && m >= 1 && m <= 12) snprintf(out, cap, "%d %s", d, MONTHS[m - 1]);
  else strlcpy(out, ymd, cap);
}

static void drawTask(const Snapshot &s, const UiState &ui, uint32_t ms) {
  const OrbTask &t = s.tasks[ui.sel];
  drawRing(s, ui, !t.done, ms);

  char label[64];
  upper(t.inbox ? "Inbox" : t.area, label, sizeof(label));
  txtCenter(inter_small, label, CX, CY - 92, MUTED, 2);
  if (t.starred) drawStar(CX, CY - 122, 10, STARRED);

  const char *note = "";
  if (t.review)
    for (uint8_t i = 0; i < s.noteCount; i++)
      if (strcmp(s.notes[i].id, t.id) == 0) note = s.notes[i].text;

  // Title: up to three lines, centered in the circle's chord.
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
  // In Review: what the agent said, small, under the title.
  if (note[0]) txtWrappedFn(inter_small, note, innerChord, CY + 30, 18, MUTED, 3);

  char meta[40] = "";
  uint16_t mcol = MUTED;
  const Mark mk = markOf(s, t);
  char when[16] = "";
  if (t.deadline[0]) shortDate(t.deadline, when, sizeof(when));
  if (t.done) { strlcpy(meta, "Done", sizeof(meta)); mcol = s.accent; }
  else if (t.review) { strlcpy(meta, "Ready for review", sizeof(meta)); mcol = INK; }
  else if (mk == MARK_OVERDUE) { snprintf(meta, sizeof(meta), "Overdue, was due %s", when); mcol = OVERDUE; }
  else if (mk == MARK_DUE) { strlcpy(meta, "Due today", sizeof(meta)); mcol = DUE_TODAY; }
  else if (t.days >= 1) {
    snprintf(meta, sizeof(meta), "On Today %u day%s", t.days, t.days == 1 ? "" : "s");
    if (t.days >= 7) mcol = STUCK;
  } else if (t.deadline[0]) snprintf(meta, sizeof(meta), "Due %s", when);
  if (meta[0] && !note[0]) txtCenter(inter_body, meta, CX, CY + 78, mcol);

  const char *hint = t.done        ? ""
                   : ui.hold > 0   ? "Keep holding"
                   : t.review      ? "Hold to accept"
                   : "Hold to complete";
  if (hint[0]) txtCenter(inter_small, hint, CX, CY + 110, ui.hold > 0 ? s.accent : FAINT, 1);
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

// The boot screen: the Septena dial, with what the orb is doing under it.
static void drawBoot(const char *status, const char *foot) {
  uint16_t *fb = gfx->fb();
  const int16_t x0 = CX - ICON_SIZE / 2, y0 = CY - ICON_SIZE / 2;   // dead center
  for (int16_t y = 0; y < ICON_SIZE; y++)
    for (int16_t x = 0; x < ICON_SIZE; x++) {
      const uint32_t i = (uint32_t)y * ICON_SIZE + x;
      const uint8_t a = iconAlpha[i];
      if (!a) continue;
      uint16_t &dst = fb[(uint32_t)(y0 + y) * SCR_W + (x0 + x)];
      dst = blend565(dst, icon565[i], a);
    }
  // What the orb is doing goes under the dial, a hint over it.
  if (status && status[0]) txtCenter(inter_body, status, CX, CY + ICON_SIZE / 2 + 34, MUTED);
  if (foot && foot[0]) txtCenter(inter_small, foot, CX, CY - ICON_SIZE / 2 - 22, FAINT, 1);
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
      if (!s.pairCode[0]) { drawBoot("Getting a sign-in code", ""); return; }
      drawCentered("Sign in", "In Septena, open Settings,", "then Approve a sign-in:", s.pairCode,
                   "The code changes every ten minutes.", INK);
      return;
    case NET_CONNECTING:
      drawBoot("Joining Wi-Fi", "Hold BOOT 5 s for Wi-Fi setup");
      return;
    case NET_NO_TIME:
      drawBoot("Setting the clock", "");
      return;
    default:
      break;
  }
  if (!s.fetchedMs) { drawBoot(s.state == NET_OFFLINE ? "Offline" : "Loading Today", ""); return; }
  if (ui.screen == SCREEN_TASK && ui.sel >= 0 && ui.sel < s.count) drawTask(s, ui, ms);
  else drawHome(s, ui, ms);
}
