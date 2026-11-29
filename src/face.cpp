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
// overdueRed = systemRed for overdue and due today (the apps use it for both),
// systemYellow for starred.
static const uint16_t OVERDUE = rgb(0xFF, 0x45, 0x3A);
static const uint16_t STARRED = rgb(0xFF, 0xD6, 0x0A);

static const int16_t CX = SCR_W / 2, CY = SCR_H / 2;
// Bands, in px from the center.
static const float RING_IN = 185, RING_OUT = 215;     // the task ring
static const float HOLLOW = 3.0f;                      // open-task outline width
static const float DUE_IN = 176.5f, DUE_OUT = 180;     // deadline line, just inside the ring
static const int DUE_SOON_DAYS = 7;
static const float SEL_IN = 221, SEL_OUT = 226;       // selection mark
static const float MARK_R = (RING_IN + RING_OUT) / 2, MARK_DOT = 4.5f;  // marks sit on the segment
static const float PROG_IN = 150, PROG_OUT = 156;     // hold-to-complete
static const float BAND_IN = PROG_IN - 2, BAND_OUT = SEL_OUT + 2;

enum Due : uint8_t { DUE_NONE = 0, DUE_SOON, DUE_TODAY, DUE_OVER };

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

// How wide each slot is, 0..1, while one opens. Only drawTodayRing sets it;
// touch always uses the equal slots.
static float slotW[MAX_TASKS];
static bool slotsMoving = false;

// Equal slots with equal gaps, starting at the top. A slot that is opening
// takes its share as it grows and the others make room.
static void layout(uint8_t n, float *a0, float *a1) {
  if (!n) return;
  const float gap = n > 24 ? 0.004f : 0.008f;
  float total = n;
  if (slotsMoving) {
    total = 0;
    for (uint8_t i = 0; i < n; i++) total += slotW[i];
    if (total <= 0) total = 1;
  }
  float at = 0;
  for (uint8_t i = 0; i < n; i++) {
    const float w = slotsMoving ? slotW[i] : 1;
    const float turn = w / total, g = gap * w;
    a0[i] = at + g / 2;
    a1[i] = at + turn - g / 2;
    at += turn;
  }
}

static void buildSegments(uint8_t n) {
  if (segSeq == n && !slotsMoving) return;
  segSeq = slotsMoving ? 0xFFFFFFFF : n;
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

// ---------------- Drawing ----------------

static float easeInOut(float x) { return x < 0.5f ? 2 * x * x : 1 - powf(-2 * x + 2, 2) / 2; }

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

// Days since 1970-01-01 of a "YYYY-MM-DD", or INT32_MIN.
static int32_t dayNumber(const char *ymd) {
  int y, m, d;
  if (sscanf(ymd, "%d-%d-%d", &y, &m, &d) != 3) return INT32_MIN;
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
  const int doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

// Where the deadline stands against the server's today.
static Due dueOf(const Snapshot &s, const OrbTask &t) {
  if (t.done || !t.deadline[0] || !s.today[0]) return DUE_NONE;
  const int32_t d = dayNumber(t.deadline), now = dayNumber(s.today);
  if (d == INT32_MIN || now == INT32_MIN) return DUE_NONE;
  return d < now ? DUE_OVER : d == now ? DUE_TODAY : d - now <= DUE_SOON_DAYS ? DUE_SOON : DUE_NONE;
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

// How one ring segment looks. Every screen builds these and drawRing draws.
struct SegStyle {
  uint16_t color;
  bool hollow;          // an empty box (open); otherwise filled
  float fill;           // hollow only: fill from the inner edge, 0..1
  bool breathe;         // Review: the fill pulses
  bool star;            // the mark is a star, not a dot
  uint16_t mark;        // mark color, 0 = none
  uint16_t due;         // deadline line color, 0 = none
  float dueLen;         // its share of the slot's width
  bool pin;             // the task to do now: the selection mark, nothing dimmed
};

static SegStyle styleOf(const Snapshot &s, const OrbTask &t) {
  SegStyle st = {segColor(s, t), segHollow(t), 0, t.review && !t.done, true, 0, 0, 0, false};
  if (t.starred && !t.done) st.mark = STARRED;
  // The line grows as the deadline nears: grey and short this week, red and
  // longer today, the whole slot once it is overdue.
  switch (dueOf(s, t)) {
    case DUE_SOON: st.due = MUTED; st.dueLen = 0.3f; break;
    case DUE_TODAY: st.due = OVERDUE; st.dueLen = 0.55f; break;
    case DUE_OVER: st.due = OVERDUE; st.dueLen = 1; break;
    default: break;
  }
  return st;
}

static void drawMark(float mx, float my, bool star, uint16_t c) {
  if (star) {
    drawStar(mx, my, 11.5f, BLACK);
    drawStar(mx, my, 9.0f, c);
    return;
  }
  uint16_t *fb = gfx->fb();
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

// sel >= 0 marks that segment and dims the others. progress >= 0 draws the
// hold ring inside, filled to that fraction.
static void drawRing(const SegStyle *st, uint8_t n, int16_t sel, float progress, uint16_t progCol,
                     uint32_t ms) {
  if (!px) return;
  buildSegments(n);
  uint16_t *fb = gfx->fb();
  const bool dim = sel >= 0;
  uint16_t colors[MAX_TASKS];
  const float breath = 0.6f + 0.4f * (0.5f + 0.5f * sinf(ms / 600.0f));
  for (uint8_t i = 0; i < n; i++) {
    uint16_t c = st[i].color;
    if (st[i].breathe) c = blend565(BLACK, c, (uint8_t)(breath * 200));
    if (dim && i != sel) c = blend565(BLACK, c, 90);
    colors[i] = c;
  }
  const uint16_t progAng = (uint16_t)(fminf(progress > 0 ? progress : 0, 0.9999f) * 65536.0f);
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(n, a0, a1);
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    if (r >= RING_IN - 1 && r <= RING_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n) continue;
      // Distance in px from the segment's two radial sides, along the arc.
      const float turn = p.ang / 65536.0f;
      const float arc = 2 * (float)M_PI * r;
      const float dS = (turn - a0[seg]) * arc, dE = (a1[seg] - turn) * arc;
      const uint8_t aR = edgeAlpha(r, RING_IN, RING_OUT);
      const uint8_t aA = edgeAlpha(dS < dE ? dS : dE, 0, 1e6f);
      uint8_t a = aR < aA ? aR : aA;
      if (st[seg].hollow) {
        // An empty box: all four sides, like a checkbox.
        uint8_t o = edgeAlpha(r, RING_IN, RING_IN + HOLLOW);
        const uint8_t o2 = edgeAlpha(r, RING_OUT - HOLLOW, RING_OUT);
        const uint8_t o3 = edgeAlpha(dS, 0, HOLLOW);
        const uint8_t o4 = edgeAlpha(dE, 0, HOLLOW);
        if (o2 > o) o = o2;
        if (o3 > o) o = o3;
        if (o4 > o) o = o4;
        // Week: part of the box fills from the inside out.
        if (st[seg].fill > 0) {
          const float top = RING_IN + st[seg].fill * (RING_OUT - RING_IN);
          const uint8_t f = edgeAlpha(r, RING_IN, top);
          if (f > o) o = f;
        }
        if (o < a) a = o;
      }
      if (a) fb[p.idx] = blend565(fb[p.idx], colors[seg], a);
    } else if (r >= DUE_IN - 1 && r <= DUE_OUT + 1) {
      const float turn = p.ang / 65536.0f;
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n || !st[seg].due) continue;
      const float half = (a1[seg] - a0[seg]) / 2 * st[seg].dueLen;
      const float off = (half - fabsf(turn - (a0[seg] + a1[seg]) / 2)) * 2 * (float)M_PI * r;
      const uint8_t aR = edgeAlpha(r, DUE_IN, DUE_OUT), aA = edgeAlpha(off, 0, 1e6f);
      uint16_t c = st[seg].due;
      if (dim && seg != sel) c = blend565(BLACK, c, 110);
      const uint8_t a = aR < aA ? aR : aA;
      if (a) fb[p.idx] = blend565(fb[p.idx], c, a);
    } else if (r >= SEL_IN - 1 && r <= SEL_OUT + 1) {
      const int8_t seg = segAt[p.ang * BUCKETS >> 16];
      if (seg < 0 || seg >= n || (sel >= 0 ? seg != sel : !st[seg].pin)) continue;
      const uint8_t a = edgeAlpha(r, SEL_IN, SEL_OUT);
      if (a) fb[p.idx] = blend565(fb[p.idx], INK, a);
    } else if (progress >= 0 && r >= PROG_IN - 1 && r <= PROG_OUT + 1) {
      const uint8_t a = edgeAlpha(r, PROG_IN, PROG_OUT);
      if (!a) continue;
      const uint16_t c = (progress > 0 && p.ang <= progAng) ? progCol : TRACK;
      fb[p.idx] = blend565(fb[p.idx], c, a);
    }
  }
  // Marks sit on the segment: a star or a dot, over a black halo.
  for (uint8_t i = 0; i < n; i++) {
    if (!st[i].mark) continue;
    uint16_t c = st[i].mark;
    if (dim && i != sel) c = blend565(BLACK, c, 110);
    const float t = (a0[i] + a1[i]) / 2 * 2 * (float)M_PI;
    drawMark(CX + sinf(t) * MARK_R, CY - cosf(t) * MARK_R, st[i].star, c);
  }
}

// A slot fills in the app's check pop time (src/motion.h, from the septena
// registry). Arrivals keep their own grow.
static const uint32_t GROW_MS = 700, FILL_MS = MOTION_CHECK_POP_MS;

static bool among(const char (*ids)[16], uint8_t n, const char *id) {
  for (uint8_t i = 0; i < n; i++) if (strcmp(ids[i], id) == 0) return true;
  return false;
}

static void drawTodayRing(const Snapshot &s, const UiState &ui, int16_t sel, float progress, uint32_t ms) {
  static SegStyle st[MAX_TASKS];
  const bool growing = ui.growAt && ms - ui.growAt < GROW_MS;
  const bool filling = ui.fillAt && ms - ui.fillAt < FILL_MS;
  const float g = growing ? easeInOut((float)(ms - ui.growAt) / GROW_MS) : 1;
  const float f = filling ? easeInOut((float)(ms - ui.fillAt) / FILL_MS) : 1;
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    st[i] = styleOf(s, t);
    if (filling && t.done && among(ui.fillIds, ui.fillN, t.id)) {
      st[i].hollow = true;      // the box fills from the inner edge out
      st[i].fill = f;
    }
    st[i].pin = ui.pinId[0] && !t.done && strcmp(t.id, ui.pinId) == 0;
    slotW[i] = growing && among(ui.growIds, ui.growN, t.id) ? g : 1;
  }
  slotsMoving = growing;
  drawRing(st, s.count, sel, progress, s.accent, ms);
  slotsMoving = false;
}

// A hand-off arrives: one thin circle opens across the ring and fades, the
// app's ripple.
static void drawRipple(const UiState &ui, uint32_t ms) {
  const float p = (float)(ms - ui.cardAt) / 1100.0f;
  if (!ui.cardAt || p >= 1 || !px) return;
  const float ease = 1 - (1 - p) * (1 - p);
  const float rad = BAND_IN + ease * (BAND_OUT - BAND_IN);
  uint16_t *fb = gfx->fb();
  for (uint32_t k = 0; k < pxCount; k++) {
    const float al = fminf(1, 2.5f - fabsf(px[k].r16 / 16.0f - rad)) * (1 - p);
    if (al > 0) fb[px[k].idx] = blend565(fb[px[k].idx], INK, (uint8_t)(al * 255));
  }
}

// Four dots at the bottom: which screen this is.
static void drawPager(View v) {
  for (uint8_t i = 0; i < VIEW_COUNT; i++) {
    const float x = CX + (i - (VIEW_COUNT - 1) / 2.0f) * 14, y = CY + 172;
    uint16_t *fb = gfx->fb();
    const uint16_t c = i == v ? INK : FAINT;
    for (int16_t py = (int16_t)(y - 4); py <= (int16_t)(y + 4); py++)
      for (int16_t pxl = (int16_t)(x - 4); pxl <= (int16_t)(x + 4); pxl++) {
        const float al = 3.0f + 0.5f - hypotf(pxl + 0.5f - x, py + 0.5f - y);
        if (al <= 0) continue;
        uint16_t &dst = fb[(uint32_t)py * SCR_W + pxl];
        dst = blend565(dst, c, al >= 1 ? 255 : (uint8_t)(al * 255));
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

bool faceGhosting(const UiState &ui, uint32_t ms) {
  return ui.ghostAt && ms - ui.ghostAt < GHOST_MS;
}

// The app's stamp ring on each slot that just filled, done here or on
// another device: one ring opening from the slot, from ringFromScale to
// ringToScale of STAMP_R at ringOpacity, ease-out over pulseRingMs
// (src/motion.h, the septena registry's motion.completion). Home ring only.
static const float STAMP_R = 18;

static bool stamping(const UiState &ui, uint32_t ms) {
  return ui.fillAt && ms - ui.fillAt < MOTION_PULSE_RING_MS;
}

static void drawStampPulse(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!stamping(ui, ms)) return;
  const float p = (float)(ms - ui.fillAt) / MOTION_PULSE_RING_MS;
  float a0[MAX_TASKS], a1[MAX_TASKS];
  layout(s.count, a0, a1);
  uint16_t *fb = gfx->fb();
  const float out = 1 - (1 - p) * (1 - p);
  const float rad = STAMP_R * (MOTION_RING_FROM_SCALE + (MOTION_RING_TO_SCALE - MOTION_RING_FROM_SCALE) * out);
  const float al0 = (1 - out) * MOTION_RING_OPACITY;
  for (uint8_t g = 0; g < ui.fillN; g++)
    for (uint8_t i = 0; i < s.count; i++) {
      if (strcmp(s.tasks[i].id, ui.fillIds[g]) != 0) continue;
      const float t = (a0[i] + a1[i]) / 2 * 2 * (float)M_PI;
      const float mx = CX + sinf(t) * MARK_R, my = CY - cosf(t) * MARK_R;
      const int16_t reach = (int16_t)(rad + 4);
      for (int16_t y = (int16_t)my - reach; y <= (int16_t)my + reach; y++) {
        if (y < 0 || y >= SCR_H) continue;
        for (int16_t x = (int16_t)mx - reach; x <= (int16_t)mx + reach; x++) {
          if (x < 0 || x >= SCR_W) continue;
          const float d = fabsf(hypotf(x + 0.5f - mx, y + 0.5f - my) - rad);
          const float al = fminf(1, fmaxf(0, 1.8f - d)) * al0;
          if (al <= 0) continue;
          uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
          dst = blend565(dst, s.accent, (uint8_t)(al * 255));
        }
      }
      break;
    }
}

bool faceAdding(const UiState &ui, uint32_t ms) {
  return ui.addAt && ms - ui.addAt < GHOST_MS;
}

// The middle for a moment: something happened on another device.
static void drawMoment(const Snapshot &s, const char *label, const char *title, uint8_t n) {
  txtCenter(inter_small, label, CX, CY - 60, s.accent, 2);
  txtWrappedFn(inter_title, title, innerChord, CY - 8, 36, INK, 3);
  if (n > 1) {
    char more[24];
    snprintf(more, sizeof(more), "and %u more", n - 1);
    txtCenter(inter_body, more, CX, CY + 106, MUTED);
  }
}

// How many of each kind wait, anywhere, less the ones just handled here.
static void waitingCounts(const Snapshot &s, uint8_t *reviews, uint8_t *questions) {
  *reviews = s.reviewCount;
  *questions = s.questionCount;
  for (uint8_t i = 0; i < s.reviewN; i++) {
    if (!s.review[i].t.done) continue;
    uint8_t &n = s.review[i].question ? *questions : *reviews;
    if (n) n--;
  }
}

// The app's agent prompt (septena docs/AGENT_PROMPT_SPEC.md): a kicker, the
// question, then the choices as a vertical list. Accept comes first, Send back
// second. A tap picks a row; a hold confirms it.
static const int16_t ROW_H = 34, ROW_GAP = 6;

uint8_t faceChoiceCount(const ReviewItem &r) { return r.question ? r.optionN : 2; }

static int16_t rowsTop(const ReviewItem &r) {
  return r.question ? CY + 96 - (int16_t)faceChoiceCount(r) * (ROW_H + ROW_GAP) + ROW_GAP : CY + 28;
}

static void rowBox(const ReviewItem &r, uint8_t i, int16_t *x, int16_t *y, int16_t *w) {
  *y = rowsTop(r) + i * (ROW_H + ROW_GAP);
  const float inner = RING_IN - 16;
  const float far = fmaxf(fabsf(*y - CY), fabsf(*y + ROW_H - CY));
  const float half = far < inner ? sqrtf(inner * inner - far * far) : 60;
  *w = (int16_t)fminf(2 * half, 250);
  *x = CX - *w / 2;
}

int8_t faceChoiceAt(const ReviewItem &r, int16_t tx, int16_t ty) {
  for (uint8_t i = 0; i < faceChoiceCount(r); i++) {
    int16_t x, y, w;
    rowBox(r, i, &x, &y, &w);
    if (tx >= x - 8 && tx < x + w + 8 && ty >= y - ROW_GAP / 2 && ty < y + ROW_H + ROW_GAP / 2) return i;
  }
  return -1;
}

int16_t facePinned(const Snapshot &s, const UiState &ui) {
  if (!ui.pinId[0]) return -1;
  for (uint8_t i = 0; i < s.count; i++)
    if (!s.tasks[i].done && strcmp(s.tasks[i].id, ui.pinId) == 0) return i;
  return -1;
}

// A pill, filled to a share of its width (the hold), over a faint body.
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
    int16_t x, y, w;
    rowBox(r, i, &x, &y, &w);
    const bool on = i == pick;
    drawPill(x, y, w, ROW_H, on ? s.accent : INK, on ? 90 : 34, s.accent, on ? hold : 0);
    const char *text = r.question ? r.options[i] : REVIEW_ROWS[i];
    const char *next;
    const uint16_t len = txtFitLine(inter_body, text, w - 28, &next);
    char line[72];
    strlcpy(line, text, len + 1u < sizeof(line) ? len + 1u : sizeof(line));
    if (*next) strlcat(line, "\xE2\x80\xA6", sizeof(line));
    txtCenter(inter_body, line, CX, y + 23, INK);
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

static void drawHome(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (const ReviewItem *r = cardItem(s, ui)) {
    drawTodayRing(s, ui, -1, !r->t.done && ui.hold > 0 ? ui.hold : -1, ms);
    drawRipple(ui, ms);
    if (r->question) {
      OrbTask asked = r->t;       // the question is the title, the task its note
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
  const int16_t pinned = facePinned(s, ui);
  drawTodayRing(s, ui, -1, pinned >= 0 && ui.hold > 0 ? ui.hold : -1, ms);
  drawStampPulse(s, ui, ms);
  if (faceGhosting(ui, ms)) {
    drawMoment(s, "JUST DONE", ui.ghostTitle, ui.ghostN);
    return;
  }
  if (faceAdding(ui, ms)) {
    char label[48] = "ADDED";
    if (ui.addWho[0]) {
      char who[28];
      upper(ui.addWho, who, sizeof(who));
      snprintf(label, sizeof(label), "ADDED BY %s", who);
    }
    drawMoment(s, label, ui.addTitle, ui.addN);
    return;
  }
  // What waits for the user has its own line, whatever else is due.
  uint8_t reviews, questions;
  waitingCounts(s, &reviews, &questions);
  if (reviews || questions) {
    char need[28];
    if (!questions) snprintf(need, sizeof(need), "%u to review", reviews);
    else if (!reviews) snprintf(need, sizeof(need), "%u question%s", questions, questions == 1 ? "" : "s");
    else snprintf(need, sizeof(need), "%u need you", reviews + questions);
    txtCenter(inter_body, need, CX, CY - 132, INK);
  }
  char clock[8];
  clockText(clock, sizeof(clock));
  txtCenter(inter_title, clock, CX, CY - 96, MUTED);
  if (!s.fetchedMs) {
    txtCenter(inter_title, "Septena", CX, CY + 30, MUTED);
    drawStatusLine(s, ui, ms);
    return;
  }
  uint8_t open = 0, stuck = 0, overdue = 0, due = 0;
  char next[11] = "";          // the nearest deadline this week
  for (uint8_t i = 0; i < s.count; i++) {
    const OrbTask &t = s.tasks[i];
    if (t.done) continue;
    open++;
    if (t.days >= 7) stuck++;
    const Due d = dueOf(s, t);
    if (d == DUE_OVER) overdue++;
    if (d == DUE_TODAY) due++;
    if (d == DUE_SOON && (!next[0] || strcmp(t.deadline, next) < 0)) strlcpy(next, t.deadline, sizeof(next));
  }
  if (!s.count || !open) {
    txtCenter(inter_title, "Today is clear", CX, CY + 30, s.accent);
    drawStatusLine(s, ui, ms);
    return;
  }
  char sub[40];
  if (pinned >= 0) {
    // One task now: it takes the middle, the count steps back.
    txtCenter(inter_small, ui.hold > 0 ? "KEEP HOLDING" : "NOW", CX, CY - 56, s.accent, 2);
    txtWrappedFn(inter_title, s.tasks[pinned].title, innerChord, CY - 12, 36, INK, 3);
    if (s.doneKnown) snprintf(sub, sizeof(sub), "%u of %u today", open, s.count);
    else snprintf(sub, sizeof(sub), "%u left today", open);
    txtCenter(inter_body, sub, CX, CY + 102, MUTED);
  } else {
    char num[8];
    snprintf(num, sizeof(num), "%u", open);
    txtCenter(inter_big, num, CX, CY + 26, INK);
    // Without the done list the total would be wrong, so it waits.
    if (s.doneKnown) snprintf(sub, sizeof(sub), "of %u", s.count);
    else strlcpy(sub, "left", sizeof(sub));
    txtCenter(inter_title, sub, CX, CY + 64, MUTED);
    txtCenter(inter_title, "today", CX, CY + 96, MUTED);
  }
  // One line of what needs attention, most urgent first.
  char note[48] = "";
  uint16_t col = MUTED;
  if (overdue && due) { snprintf(note, sizeof(note), "%u overdue, %u due today", overdue, due); col = OVERDUE; }
  else if (overdue) { snprintf(note, sizeof(note), "%u overdue", overdue); col = OVERDUE; }
  else if (due) { snprintf(note, sizeof(note), "%u due today", due); col = OVERDUE; }
  else if (stuck) { snprintf(note, sizeof(note), "%u stuck 7+ days", stuck); col = STUCK; }
  else if (next[0]) {
    char when[24];
    dayName(next, when, sizeof(when));
    snprintf(note, sizeof(note), "Next due %s", when);
  }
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
  drawTodayRing(s, ui, ui.sel, t.done ? -1 : ui.hold, ms);

  char label[64];
  upper(t.inbox ? "Inbox" : t.area, label, sizeof(label));
  txtCenter(inter_small, label, CX, CY - 92, MUTED, 2);
  if (t.starred) drawStar(CX, CY - 122, 10, STARRED);

  const char *note = "";
  if (t.review)
    for (uint8_t i = 0; i < s.reviewN; i++)
      if (strcmp(s.review[i].t.id, t.id) == 0) note = s.review[i].note;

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
  const Due mk = dueOf(s, t);
  char when[16] = "";
  if (t.deadline[0]) shortDate(t.deadline, when, sizeof(when));
  if (t.done) { strlcpy(meta, "Done", sizeof(meta)); mcol = s.accent; }
  else if (t.review) { strlcpy(meta, "Ready for review", sizeof(meta)); mcol = INK; }
  else if (mk == DUE_OVER) { snprintf(meta, sizeof(meta), "Overdue, was due %s", when); mcol = OVERDUE; }
  else if (mk == DUE_TODAY) { strlcpy(meta, "Due today", sizeof(meta)); mcol = OVERDUE; }
  else if (mk == DUE_SOON && t.days < 7) {
    char day[24];
    dayName(t.deadline, day, sizeof(day));
    snprintf(meta, sizeof(meta), "Due %s", day);
  }
  else if (t.days >= 1) {
    snprintf(meta, sizeof(meta), "On Today %u day%s", t.days, t.days == 1 ? "" : "s");
    if (t.days >= 7) mcol = STUCK;
  } else if (t.deadline[0]) snprintf(meta, sizeof(meta), "Due %s", when);
  if (meta[0] && !note[0]) txtCenter(inter_body, meta, CX, CY + 78, mcol);

  const char *hint = t.done        ? ""
                   : ui.hold > 0   ? "Keep holding"
                   : t.review      ? "Hold to accept"
                   : strcmp(t.id, ui.pinId) == 0 ? "Hold to complete, tap to unpin"
                                   : "Hold to complete, tap to pin";
  if (hint[0]) txtCenter(inter_small, hint, CX, CY + 110, ui.hold > 0 ? s.accent : FAINT, 1);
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

// Week ahead: seven boxes from tomorrow, each filled by how full that day is,
// a red dot on a day with a deadline. The middle shows the chosen day.
static void drawWeek(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!s.weekValid) {
    txtCenter(inter_title, "Week ahead", CX, CY - 10, INK);
    txtCenter(inter_body, "Loading", CX, CY + 24, MUTED);
    return;
  }
  uint8_t most = 1;
  for (uint8_t k = 0; k < 7; k++) if (s.week[k].count > most) most = s.week[k].count;
  SegStyle st[7];
  for (uint8_t k = 0; k < 7; k++) {
    const WeekDay &w = s.week[k];
    st[k] = {s.accent, true, w.count ? 0.15f + 0.85f * w.count / most : 0, false, false,
             (uint16_t)(w.due ? OVERDUE : 0), 0, 0, false};
  }
  const int16_t sel = ui.weekSel >= 0 && ui.weekSel < 7 ? ui.weekSel : 0;
  drawRing(st, 7, sel, -1, s.accent, ms);
  const WeekDay &w = s.week[sel];
  char name[24];
  dayName(w.date, name, sizeof(name));
  txtCenter(inter_small, sel == 0 ? "TOMORROW" : "WEEK AHEAD", CX, CY - 104, MUTED, 2);
  txtCenter(inter_title, name, CX, CY - 64, INK);
  char cnt[32];
  if (w.count) snprintf(cnt, sizeof(cnt), "%u task%s%s", w.count, w.count == 1 ? "" : "s", w.due ? ", a deadline" : "");
  else strlcpy(cnt, w.due ? "A deadline" : "Nothing planned", sizeof(cnt));
  txtCenter(inter_body, cnt, CX, CY - 32, w.due ? OVERDUE : MUTED);
  int16_t y = CY + 6;
  for (uint8_t i = 0; i < w.titleN; i++) {
    int16_t xl;
    const int16_t width = innerChord(y, &xl);
    const char *next;
    const uint16_t len = txtFitLine(inter_body, w.titles[i], width - 10, &next);
    char line[72];
    strlcpy(line, w.titles[i], len + 1 < sizeof(line) ? len + 1 : sizeof(line));
    if (*next) strlcat(line, "\xE2\x80\xA6", sizeof(line));
    txtCenter(inter_body, line, CX, y, INK);
    y += 28;
  }
  if (w.count > w.titleN) {
    char more[24];
    snprintf(more, sizeof(more), "and %u more", w.count - w.titleN);
    txtCenter(inter_small, more, CX, y, FAINT, 1);
  }
}

// One item in the middle: label, title, an optional note,
// and what a hold does.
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
  txtCenter(inter_small, hint, CX, CY + 118, t.done ? s.accent : hold > 0 ? s.accent : FAINT, 1);
}

static void drawReview(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!s.reviewN) {
    txtCenter(inter_small, "REVIEW", CX, CY - 104, MUTED, 2);
    txtCenter(inter_title, "Nothing to review", CX, CY, INK);
    txtCenter(inter_body, "Agents hand work back here", CX, CY + 34, MUTED);
    return;
  }
  SegStyle st[MAX_REVIEW];
  for (uint8_t i = 0; i < s.reviewN; i++) {
    const OrbTask &t = s.review[i].t;
    st[i] = {t.done ? s.accent : INK, false, 0, !t.done, false, 0, 0, 0, false};
  }
  const int16_t sel = ui.reviewSel >= 0 && ui.reviewSel < s.reviewN ? ui.reviewSel : 0;
  const OrbTask &t = s.review[sel].t;
  drawRing(st, s.reviewN, sel, t.done ? -1 : ui.hold, s.accent, ms);
  const ReviewItem &r = s.review[sel];
  if (t.done) {
    static const char *const DONE[] = {"", "Accepted", "Sent back", "Answered"};
    drawItem(s, r.question ? "YOUR AGENT ASKED" : "REVIEW", t, "", "", DONE[r.handled], 0);
    return;
  }
  char label[48];
  if (s.reviewN > 1) snprintf(label, sizeof(label), "%s %u OF %u", r.question ? "ASKS" : "REVIEW", sel + 1, s.reviewN);
  else strlcpy(label, r.question ? "YOUR AGENT ASKS" : "REVIEW REQUESTED", sizeof(label));
  txtCenter(inter_small, label, CX, CY - 122, MUTED, 2);
  const int8_t pick = r.question ? ui.pick : ui.pick < 0 ? 0 : ui.pick;
  if (r.question) {
    // The question is what to read; the task names it, small.
    const char *next;
    int16_t xl;
    const uint16_t len = txtFitLine(inter_small, t.title, innerChord(CY - 100, &xl) - 10, &next);
    char line[112];
    strlcpy(line, t.title, len + 1u < sizeof(line) ? len + 1u : sizeof(line));
    if (*next) strlcat(line, "\xE2\x80\xA6", sizeof(line));
    txtCenter(inter_small, line, CX, CY - 100, FAINT);
    const int16_t room = (rowsTop(r) - 10 - (CY - 92)) / 24;
    txtWrappedFn(inter_body, r.note[0] ? r.note : t.title, innerChord, CY - 72, 24, INK, room > 0 ? room : 1);
  } else {
    txtWrappedFn(inter_title, t.title, innerChord, CY - 84, 34, INK, 2);
    txtWrappedFn(inter_small, r.note[0] ? r.note : "Ready for review", innerChord, CY - 22, 18, MUTED, 3);
  }
  drawChoices(s, r, pick, ui.hold);
  const char *hint = ui.hold > 0 ? "Keep holding"
                     : pick < 0  ? (r.moreOptions ? "More on your phone" : "Tap to choose")
                     : r.question ? "Hold to answer"
                     : pick == 0  ? "Hold to accept"
                                  : "Hold to send back";
  txtCenter(inter_small, hint, CX, CY + 128, ui.hold > 0 ? s.accent : FAINT, 1);
}

// Today cleared: the app's `.arc` flourish (CommitMotion.swift), orbiting the
// ring the way it orbits the day dial on the phone. One clockwise turn from
// the top in 0.8 s, ease-in-out; a comet head in the accent with a tail over
// the last 22% of the turn, a soft glow under a crisp line; fade in over
// 0.12 s, fade out over 0.4 s from just before the end.
// Every number is the registry's motion.cleared orbit (src/motion.h).
static const uint32_t ARC_TRAVEL_MS = MOTION_CLEARED_ORBIT_TRAVEL_MS, ARC_FADE_IN_MS = MOTION_CLEARED_FADE_IN_MS,
                      ARC_FADE_OUT_MS = MOTION_CLEARED_FADE_OUT_MS;
static const float ARC_R = MARK_R;


bool faceCelebrating(const UiState &ui, uint32_t ms) {
  return ui.clearedAt && ms - ui.clearedAt < ARC_TRAVEL_MS + ARC_FADE_OUT_MS;
}

static void drawArcFlourish(const Snapshot &s, const UiState &ui, uint32_t ms) {
  if (!faceCelebrating(ui, ms) || !px) return;
  const uint32_t el = ms - ui.clearedAt;
  const float t = easeInOut(fminf(1.0f, (float)el / ARC_TRAVEL_MS));
  float op = fminf(1.0f, (float)el / ARC_FADE_IN_MS);
  const uint32_t outFrom = ARC_TRAVEL_MS - MOTION_CLEARED_FADE_OUT_LEAD_MS;
  if (el > outFrom) op *= fmaxf(0, 1 - (float)(el - outFrom) / ARC_FADE_OUT_MS);
  if (op <= 0) return;
  const float tail0 = fmaxf(0, t - MOTION_CLEARED_ORBIT_TAIL);
  uint16_t *fb = gfx->fb();
  for (uint32_t k = 0; k < pxCount; k++) {
    const RingPx &p = px[k];
    const float r = p.r16 / 16.0f;
    const float dr = fabsf(r - ARC_R);
    if (dr > 7) continue;
    const float a = p.ang / 65536.0f;
    if (a < tail0 || a > t) continue;
    // The tail thins toward its end.
    const float along = t > tail0 ? (a - tail0) / (t - tail0) : 1;
    const float glow = fmaxf(0, 1 - dr / 7) * 0.5f;
    const float crisp = fminf(1, fmaxf(0, 1.75f - dr)) * 0.9f;
    const float al = fmaxf(glow, crisp) * op * (0.35f + 0.65f * along);
    fb[p.idx] = blend565(fb[p.idx], s.accent, (uint8_t)(fminf(al, 1) * 255));
  }
  const float ang = t * 2 * (float)M_PI;
  const float hx = CX + sinf(ang) * ARC_R, hy = CY - cosf(ang) * ARC_R;
  for (int16_t y = (int16_t)(hy - 12); y <= (int16_t)(hy + 12); y++)
    for (int16_t x = (int16_t)(hx - 12); x <= (int16_t)(hx + 12); x++) {
      const float d = hypotf(x + 0.5f - hx, y + 0.5f - hy);
      const float al = fminf(1, fmaxf(0, 9.5f - d)) * op;
      if (al <= 0) continue;
      uint16_t &dst = fb[(uint32_t)y * SCR_W + x];
      dst = blend565(dst, s.accent, (uint8_t)(al * 255));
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
  if (foot && foot[0]) txtWrapped(inter_small, foot, CX - 140, y + 26, 280, 18, FAINT, 3, true);
}

// The boot screen: the Septena dial, with what the orb is doing over it.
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
  // What the orb is doing goes over the dial, a hint under it.
  if (status && status[0]) txtCenter(inter_body, status, CX, CY - ICON_SIZE / 2 - 22, MUTED);
  if (foot && foot[0]) txtCenter(inter_small, foot, CX, CY + ICON_SIZE / 2 + 32, FAINT, 1);
}

bool faceMoving(const UiState &ui, uint32_t ms) {
  return faceCelebrating(ui, ms) || faceGhosting(ui, ms) || faceAdding(ui, ms) || faceCard(ui) ||
         (ui.growAt && ms - ui.growAt < GROW_MS + 100) || (ui.fillAt && ms - ui.fillAt < FILL_MS + 100) || stamping(ui, ms);
}

// The middle fades in when it changes to something else, so nothing cuts. The
// ring never fades: it is the same ring.
static const uint32_t SOFT_MS = 180;
static void softenMiddle(const UiState &ui, uint32_t ms) {
  const uint8_t kind = ui.view != VIEW_TODAY ? 1 + ui.view
                       : faceCard(ui)        ? 10
                       : ui.sel >= 0         ? 11
                       : faceGhosting(ui, ms) ? 12
                       : faceAdding(ui, ms)   ? 13 : 0;
  static uint8_t last = 0;
  static uint32_t at = 0;
  if (kind != last) { last = kind; at = ms ? ms : 1; }
  if (!at || ms - at >= SOFT_MS) return;
  const uint8_t keep = (uint8_t)(255 * (ms - at) / SOFT_MS);
  uint16_t *fb = gfx->fb();
  const int16_t r = (int16_t)PROG_IN - 4;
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
  switch (ui.view) {
    case VIEW_WEEK: drawWeek(s, ui, ms); break;
    case VIEW_REVIEW: drawReview(s, ui, ms); break;
    default:
      if (ui.sel >= 0 && ui.sel < s.count) drawTask(s, ui, ms);
      else drawHome(s, ui, ms);
      drawArcFlourish(s, ui, ms);
  }
  softenMiddle(ui, ms);
  drawPager(ui.view);
}
