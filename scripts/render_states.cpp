// Native host renderer for Septena Orb state documentation.
// Compiles the real firmware rendering code (src/face.cpp + src/text.cpp) against
// minimal host shims (scripts/sim/) and saves pixel-exact 484x484 RGBA PNGs with
// a circular AMOLED bezel cutout into docs/screens/.
//
// Build & run from the orb repo root:
//   clang++ -std=c++17 -O2 -DBOARD_ROUND_175 -Iscripts/sim -Isrc \
//     scripts/render_states.cpp src/face.cpp src/text.cpp -lz -o /tmp/orb_render
//   /tmp/orb_render docs/screens

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <zlib.h>

#include <string>
#include <vector>

#include "board_display.h"
#include "face.h"

static uint16_t hostFb[SCR_W * SCR_H];
PortraitCanvas::PortraitCanvas(Arduino_G *) { _framebuffer = hostFb; }
bool PortraitCanvas::begin(int32_t) { _framebuffer = hostFb; return true; }
void PortraitCanvas::clear(uint16_t color) {
  if (color == 0) {
    memset(_framebuffer, 0, sizeof(hostFb));
  } else {
    for (int32_t i = 0; i < SCR_W * SCR_H; i++) _framebuffer[i] = color;
  }
}
void PortraitCanvas::flush(bool) {}

static PortraitCanvas canvas(nullptr);
PortraitCanvas *gfx = &canvas;
XPowersPMU PMU;
bool pmuOk = false;

static time_t simNowEpoch = 1795945320;
extern "C" time_t time(time_t *p) {
  if (p) *p = simNowEpoch;
  return simNowEpoch;
}

// ---------------- Minimal RGBA PNG writer (zlib) ----------------

static void putBe32(std::vector<uint8_t> &out, uint32_t v) {
  out.push_back((uint8_t)((v >> 24) & 0xFF));
  out.push_back((uint8_t)((v >> 16) & 0xFF));
  out.push_back((uint8_t)((v >> 8) & 0xFF));
  out.push_back((uint8_t)(v & 0xFF));
}

static void putChunk(std::vector<uint8_t> &out, const char type[4],
                     const uint8_t *data, size_t len) {
  putBe32(out, (uint32_t)len);
  const size_t typePos = out.size();
  out.insert(out.end(), type, type + 4);
  if (len) out.insert(out.end(), data, data + len);
  uLong crc = crc32(0L, Z_NULL, 0);
  crc = crc32(crc, out.data() + typePos, (uInt)(len + 4));
  putBe32(out, (uint32_t)crc);
}

static bool writePngRgba(const std::string &path, int w, int h,
                         const std::vector<uint8_t> &rgba) {
  std::vector<uint8_t> raw;
  raw.reserve((size_t)h * (size_t)(w * 4 + 1));
  for (int y = 0; y < h; y++) {
    raw.push_back(0);  // filter type: None
    const uint8_t *row = rgba.data() + (size_t)y * (size_t)w * 4;
    raw.insert(raw.end(), row, row + (size_t)w * 4);
  }
  uLongf compCap = compressBound((uLong)raw.size());
  std::vector<uint8_t> comp(compCap);
  if (compress2(comp.data(), &compCap, raw.data(), (uLong)raw.size(), 9) != Z_OK) {
    return false;
  }
  comp.resize(compCap);

  static const uint8_t SIG[8] = {137, 80, 78, 71, 13, 10, 26, 10};
  std::vector<uint8_t> png(SIG, SIG + 8);
  std::vector<uint8_t> ihdr;
  putBe32(ihdr, (uint32_t)w);
  putBe32(ihdr, (uint32_t)h);
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(6);  // color type: RGBA
  ihdr.push_back(0);  // compression
  ihdr.push_back(0);  // filter
  ihdr.push_back(0);  // interlace
  putChunk(png, "IHDR", ihdr.data(), ihdr.size());
  putChunk(png, "IDAT", comp.data(), comp.size());
  putChunk(png, "IEND", nullptr, 0);

  FILE *f = fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = fwrite(png.data(), 1, png.size(), f) == png.size();
  fclose(f);
  return ok;
}

static void saveRoundCutout(const std::string &path) {
  const int pad = 9;
  const int W = SCR_W + pad * 2;  // 484
  const int H = SCR_H + pad * 2;  // 484
  const float cx = W * 0.5f;
  const float cy = H * 0.5f;
  const float rGlass = SCR_W * 0.5f;   // 233.0
  const float rBezel = rGlass + 6.5f;  // 239.5
  const uint16_t *fb = gfx->fb();

  std::vector<uint8_t> rgba((size_t)W * (size_t)H * 4, 0);
  for (int y = 0; y < H; y++) {
    for (int x = 0; x < W; x++) {
      const float dx = (x + 0.5f) - cx;
      const float dy = (y + 0.5f) - cy;
      const float r = hypotf(dx, dy);
      if (r > rBezel + 1.0f) continue;

      float cr = 22.0f, cg = 22.0f, cb = 24.0f;  // matte dark hardware bezel
      // Subtle specular ring near outer bezel rim so the orb reads cleanly on dark & light themes.
      const float rimDist = fabsf(r - (rBezel - 1.2f));
      if (rimDist < 1.2f) {
        const float rim = (1.0f - rimDist / 1.2f) * 0.35f;
        cr += rim * 48.0f;
        cg += rim * 48.0f;
        cb += rim * 52.0f;
      }

      if (r < rGlass + 0.75f) {
        const int sx = x - pad;
        const int sy = y - pad;
        float gr = 0, gg = 0, gb = 0;
        if (sx >= 0 && sx < SCR_W && sy >= 0 && sy < SCR_H) {
          const uint16_t c565 = fb[sy * SCR_W + sx];
          const uint8_t r5 = (c565 >> 11) & 0x1F;
          const uint8_t g6 = (c565 >> 5) & 0x3F;
          const uint8_t b5 = c565 & 0x1F;
          gr = (float)((r5 << 3) | (r5 >> 2));
          gg = (float)((g6 << 2) | (g6 >> 4));
          gb = (float)((b5 << 3) | (b5 >> 2));
        }
        const float glassCov = fminf(1.0f, fmaxf(0.0f, rGlass + 0.5f - r));
        cr = gr * glassCov + cr * (1.0f - glassCov);
        cg = gg * glassCov + cg * (1.0f - glassCov);
        cb = gb * glassCov + cb * (1.0f - glassCov);
      }

      const float outerCov = fminf(1.0f, fmaxf(0.0f, rBezel + 0.5f - r));
      const size_t idx = ((size_t)y * (size_t)W + (size_t)x) * 4;
      rgba[idx + 0] = (uint8_t)fminf(255.0f, fmaxf(0.0f, roundf(cr)));
      rgba[idx + 1] = (uint8_t)fminf(255.0f, fmaxf(0.0f, roundf(cg)));
      rgba[idx + 2] = (uint8_t)fminf(255.0f, fmaxf(0.0f, roundf(cb)));
      rgba[idx + 3] = (uint8_t)fminf(255.0f, fmaxf(0.0f, roundf(outerCov * 255.0f)));
    }
  }
  if (!writePngRgba(path, W, H, rgba)) {
    fprintf(stderr, "failed to write %s\n", path.c_str());
    exit(1);
  }
  printf("wrote %s\n", path.c_str());
}

// ---------------- Deterministic fixture builders ----------------

static time_t makeUtcEpoch(int year, int month, int day, int hour, int minute, int second = 0) {
  struct tm t = {};
  t.tm_year = year - 1900;
  t.tm_mon = month - 1;
  t.tm_mday = day;
  t.tm_hour = hour;
  t.tm_min = minute;
  t.tm_sec = second;
  return timegm(&t);
}

static OrbTask makeTask(const char *id, const char *title, const char *area,
                        DueState due = DUE_NONE, const char *deadline = "",
                        bool done = false, bool inbox = false, bool starred = false,
                        bool stuck = false, bool working = false, bool workedOnToday = false,
                        bool review = false, const char *waitingOn = "",
                        const char *areaEmoji = "", bool proposal = false, uint16_t days = 0) {
  OrbTask t = {};
  strlcpy(t.id, id, sizeof(t.id));
  strlcpy(t.title, title, sizeof(t.title));
  strlcpy(t.area, area, sizeof(t.area));
  strlcpy(t.areaEmoji, areaEmoji, sizeof(t.areaEmoji));
  strlcpy(t.deadline, deadline, sizeof(t.deadline));
  strlcpy(t.waitingOn, waitingOn, sizeof(t.waitingOn));
  t.dueState = due;
  t.done = done;
  t.inbox = inbox;
  t.proposal = proposal;
  t.starred = starred;
  t.stuck = stuck;
  t.working = working;
  t.workedOnToday = workedOnToday;
  t.review = review;
  t.days = days;
  return t;
}

static uint16_t simAccent565 = 0x3BFA;  // OLED-tuned Colorful (#3B7FD6) in RGB565

static uint16_t parseHex565(const char *hex) {
  if (!hex || hex[0] != '#' || strlen(hex) != 7) return 0x3BFA;
  const uint32_t v = (uint32_t)strtoul(hex + 1, nullptr, 16);
  const uint8_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static Snapshot makeBaseSnapshot() {
  Snapshot s = {};
  s.state = NET_READY;
  s.doneKnown = true;
  s.fetchedMs = 1000;
  s.accent = simAccent565;
  strlcpy(s.today, "2026-11-30", sizeof(s.today));
  s.dailyReviewH = 18;
  s.dailyReviewM = 0;
  s.quietFromH = 23;
  s.quietToH = 7;

  // 14 tasks illustrating Today's exact Area-grouped order (Inbox, then Area clusters, then Done).
  OrbTask list[] = {
      makeTask("t01", "File studio electricity invoice", "", DUE_NONE, "", false, true, false, false, false, false, false, "", "", true, 0),
      makeTask("t02", "Approve snapshot PR", "Septena", DUE_NONE, "", false, false, false, false, false, false, true, "", "☑️"),
      makeTask("t03", "Finalize Q4 hardware BOM", "Septena", DUE_PAST, "2026-11-28", false, false, true, false, false, false, false, "", "☑️"),
      makeTask("t04", "Draft release notes for 2.4", "Septena", DUE_TODAY, "2026-11-30", false, false, false, false, false, false, false, "", "☑️"),
      makeTask("t05", "Refactor ring SDF shader", "Envisioning", DUE_NONE, "", false, false, false, false, true, false, false, "", "🧬"),
      makeTask("t06", "Review prototype enclosure CAD", "Envisioning", DUE_SOON, "2026-12-03", false, false, false, false, false, false, false, "Elena", "🧬"),
      makeTask("t07", "Renew studio domain", "Admin", DUE_NONE, "", false, false, false, true, false, false, false, "", "🏆", false, 10),
      makeTask("t08", "Upload Q4 expense receipts", "Admin", DUE_SOON, "2026-12-04", false, false, true, false, false, false, false, "", "🏆"),
      makeTask("t09", "Book December train tickets", "Travel", DUE_NONE, "", false, false, false, false, false, false, false, "", "💺"),
      makeTask("t10", "Morning inbox triage", "Admin", DUE_NONE, "", true, false, false, false, false, false, false, "", "🏆"),
      makeTask("t11", "Ship CD5 companion API", "Septena", DUE_NONE, "", true, false, false, false, false, false, false, "", "☑️"),
      makeTask("t12", "Update house language guide", "Envisioning", DUE_NONE, "", true, false, false, false, false, false, false, "", "🧬"),
      makeTask("t13", "Calibrate AMOLED brightness", "Projects", DUE_NONE, "", true, false, false, false, false, false, false, "", "💡"),
      makeTask("t14", "Sync with design team", "Health", DUE_NONE, "", true, false, false, false, false, false, false, "", "🫀"),
  };
  s.count = (uint8_t)(sizeof(list) / sizeof(list[0]));
  for (uint8_t i = 0; i < s.count; i++) s.tasks[i] = list[i];
  s.openTotal = 9;
  s.doneTodayCount = 5;
  s.workingCount = 1;
  s.dueTodayCount = 1;
  s.pastDueCount = 1;
  s.reviewCount = 1;
  s.questionCount = 1;

  // Two review items: 1 question + 1 hand-off.
  s.reviewN = 2;
  s.review[0] = {};
  s.review[0].t = makeTask("q01", "Pick firmware channel for beta testers", "Septena", DUE_NONE, "", false, false, false, false, false, false, true);
  strlcpy(s.review[0].note, "Should the desk orb default to stable or weekly builds?", sizeof(s.review[0].note));
  strlcpy(s.review[0].key, "q1", sizeof(s.review[0].key));
  s.review[0].question = true;
  s.review[0].optionN = 3;
  strlcpy(s.review[0].options[0], "Stable releases", sizeof(s.review[0].options[0]));
  strlcpy(s.review[0].options[1], "Weekly beta", sizeof(s.review[0].options[1]));
  strlcpy(s.review[0].options[2], "Ask me later", sizeof(s.review[0].options[2]));

  s.review[1] = {};
  s.review[1].t = s.tasks[1];
  strlcpy(s.review[1].note, "All 831 backend tests passed and OpenAPI spec is updated.", sizeof(s.review[1].note));
  strlcpy(s.review[1].key, "2026-11-30T09:10:00Z", sizeof(s.review[1].key));
  s.review[1].question = false;

  // Week ahead fixture.
  s.weekValid = true;
  const char *dates[7] = {"2026-12-01", "2026-12-02", "2026-12-03", "2026-12-04", "2026-12-05", "2026-12-06", "2026-12-07"};
  const uint8_t counts[7] = {5, 3, 6, 4, 2, 1, 4};
  const bool dues[7] = {false, false, true, true, false, false, false};
  for (int i = 0; i < 7; i++) {
    s.week[i] = {};
    strlcpy(s.week[i].date, dates[i], sizeof(s.week[i].date));
    s.week[i].count = counts[i];
    s.week[i].due = dues[i];
  }
  s.week[0].titleN = 5;
  strlcpy(s.week[0].titles[0], "Review PCB revision B", sizeof(s.week[0].titles[0]));
  strlcpy(s.week[0].titles[1], "Customer onboarding call", sizeof(s.week[0].titles[1]));
  strlcpy(s.week[0].titles[2], "Test TRMNL e-ink snapshot", sizeof(s.week[0].titles[2]));
  strlcpy(s.week[0].titles[3], "Order matte aluminum bezels", sizeof(s.week[0].titles[3]));
  strlcpy(s.week[0].titles[4], "Write O3c changelog notes", sizeof(s.week[0].titles[4]));

  return s;
}

static void renderShot(const std::string &dir, const char *name,
                       const Snapshot &s, const UiState &ui, uint32_t ms) {
  // Settle softenMiddle() so static transition dimming never fades the capture.
  faceDraw(s, ui, ms > 300 ? ms - 300 : 1);
  faceDraw(s, ui, ms);
  saveRoundCutout(dir + "/" + name);
}

int main(int argc, char **argv) {
  std::string outDir = "docs/screens";
  bool featuredOnly = false;
  bool loopsOnly = false;
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--accent") == 0 && i + 1 < argc) {
      simAccent565 = parseHex565(argv[++i]);
    } else if (strcmp(argv[i], "--featured") == 0) {
      featuredOnly = true;
    } else if (strcmp(argv[i], "--loops") == 0) {
      loopsOnly = true;
    } else {
      outDir = argv[i];
    }
  }
  mkdir(outDir.c_str(), 0755);

  setenv("TZ", "UTC0", 1);
  tzset();
  faceBegin();

  const uint32_t baseMs = 50000;

  if (loopsOnly) {
    // Extra gesture frames for /orb concept loops: mid-hold arc and Do stop/keep-going menu.
    {
      simNowEpoch = makeUtcEpoch(2026, 11, 30, 9, 44);
      Snapshot s = makeBaseSnapshot();
      UiState ui = {};
      ui.sel = 3;  // "Draft release notes for 2.4"
      ui.hold = 0.68f;
      renderShot(outDir, "hold-complete.png", s, ui, baseMs + 15000);
    }
    {
      simNowEpoch = makeUtcEpoch(2026, 11, 30, 14, 21);
      Snapshot s = makeBaseSnapshot();
      s.doing.active = true;
      strlcpy(s.doing.sessionId, "do_1", sizeof(s.doing.sessionId));
      strlcpy(s.doing.taskId, "t04", sizeof(s.doing.taskId));
      strlcpy(s.doing.title, "Draft release notes for 2.4", sizeof(s.doing.title));
      s.doing.startedEpoch = simNowEpoch - (8 * 60 + 48);
      s.doing.plannedMinutes = 25;
      UiState ui = {};
      ui.doMenu = true;
      renderShot(outDir, "do-menu.png", s, ui, baseMs + 16000);
    }
    return 0;
  }

  // 1. Daytime Today face (all ring segment states visible)
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 9, 42);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    renderShot(outDir, "today.png", s, ui, baseMs);
  }

  // 2. Evening Done-first face (after 18:00 dailyReviewTime)
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 19, 15);
    Snapshot s = makeBaseSnapshot();
    // Flip 4 more tasks done for a realistic evening balance (9 done, 5 left)
    for (int i = 5; i <= 8; i++) s.tasks[i].done = true;
    s.openTotal = 5;
    s.doneTodayCount = 9;
    UiState ui = {};
    renderShot(outDir, "evening.png", s, ui, baseMs + 1000);
  }

  // 3. Day cleared + burst mid-flight (ring fading, sparks out)
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 17, 40);
    Snapshot s = makeBaseSnapshot();
    s.count = 10;
    for (int i = 0; i < s.count; i++) {
      s.tasks[i].done = true;
      s.tasks[i].review = false;
      s.tasks[i].working = false;
      s.tasks[i].stuck = false;
      s.tasks[i].dueState = DUE_NONE;
    }
    s.openTotal = 0;
    s.doneTodayCount = 10;
    s.reviewCount = 0;
    s.questionCount = 0;
    s.reviewN = 0;
    s.workingCount = 0;
    s.dueTodayCount = 0;
    s.pastDueCount = 0;
    UiState ui = {};
    ui.clearedAt = baseMs + 2000 - 260;  // ring near peak, sparks a third of the way out
    renderShot(outDir, "cleared.png", s, ui, baseMs + 2000);
  }

  // 4. Active Do session (continuous timer ring)
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 14, 20);
    Snapshot s = makeBaseSnapshot();
    s.doing.active = true;
    strlcpy(s.doing.sessionId, "do_1", sizeof(s.doing.sessionId));
    strlcpy(s.doing.taskId, "t04", sizeof(s.doing.taskId));
    strlcpy(s.doing.title, "Draft release notes for 2.4", sizeof(s.doing.title));
    s.doing.startedEpoch = simNowEpoch - (8 * 60 + 48);  // 16:12 left of 25:00
    s.doing.plannedMinutes = 25;
    UiState ui = {};
    renderShot(outDir, "doing.png", s, ui, baseMs + 3000);
  }

  // 5. Selected task view
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 9, 42);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    ui.sel = 2;  // "Finalize Q4 hardware BOM" (starred + overdue)
    renderShot(outDir, "task.png", s, ui, baseMs + 4000);
  }

  // 6. Witness interruption: Done (Beat 2 after Beat 1 fill/stamp/spotlight lead)
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 15);
    Snapshot s = makeBaseSnapshot();
    s.tasks[3].done = true;
    UiState ui = {};
    const uint32_t t = baseMs + 5000;
    ui.ghostAt = t - (WITNESS_LEAD_MS + 360);
    ui.ghostN = 1;
    strlcpy(ui.ghostTitle, "Draft release notes for 2.4", sizeof(ui.ghostTitle));
    ui.fillAt = t - (WITNESS_LEAD_MS + 360);
    ui.fillN = 1;
    strlcpy(ui.fillIds[0], "t04", sizeof(ui.fillIds[0]));
    strlcpy(ui.pinId, "t04", sizeof(ui.pinId));
    ui.pinIdx = 3;
    strlcpy(ui.spotlightId, "t04", sizeof(ui.spotlightId));
    renderShot(outDir, "witness-done.png", s, ui, t);
  }

  // 7. Witness interruption: Added (Beat 2: hollow rounded-square + plus + outward radial wave + hold arc)
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 22);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    const uint32_t t = baseMs + 6000;
    ui.addAt = t - (WITNESS_LEAD_MS + 380);
    ui.addN = 1;
    strlcpy(ui.addWho, "Claude", sizeof(ui.addWho));
    strlcpy(ui.addTitle, "Verify companion ETag cache", sizeof(ui.addTitle));
    strlcpy(ui.spotlightId, "t01", sizeof(ui.spotlightId));
    renderShot(outDir, "witness-added.png", s, ui, t);
  }

  // 8. Witness interruption: Let go (Beat 2: muted checkbox + dash + inward radial wave + CCW hold arc)
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 30);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    const uint32_t t = baseMs + 7000;
    ui.letGoAt = t - (WITNESS_LEAD_MS + 340);
    ui.letGoN = 1;
    strlcpy(ui.letGoTitle, "Compare alternate bezel vendors", sizeof(ui.letGoTitle));
    renderShot(outDir, "witness-letgo.png", s, ui, t);
  }

  // 9. Incoming Review arrival card over Today ring
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 35);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    const uint32_t t = baseMs + 8000;
    ui.cardAt = t - 360;
    ui.cardN = 1;
    strlcpy(ui.cardId, "t02", sizeof(ui.cardId));
    renderShot(outDir, "review-card.png", s, ui, t);
  }

  // 10. Review screen (agent question with multiple-choice options)
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 40);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    ui.view = VIEW_REVIEW;
    ui.reviewSel = 0;
    ui.pick = 0;
    renderShot(outDir, "review.png", s, ui, baseMs + 9000);
  }

  // 11. Sign-in pairing screen (server-rendered 29x29 QR matrix + fallback code)
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 50);
    Snapshot s = {};
    s.state = NET_PAIRING;
    strlcpy(s.pairCode, "K7M4Q9PX", sizeof(s.pairCode));
    s.pairQrSize = 29;
    auto setBit = [&](int r, int c, bool dark) {
      const size_t idx = (size_t)r * 29 + (size_t)c;
      if (dark) s.pairQrBits[idx >> 3] |= (uint8_t)(1u << (idx & 7));
      else s.pairQrBits[idx >> 3] &= (uint8_t)~(1u << (idx & 7));
    };
    // Deterministic data fill + authentic QR Version 3 (29x29) finder, timing, and alignment patterns.
    uint32_t seed = 0x5E97E4A1u;
    for (int r = 0; r < 29; r++) {
      for (int c = 0; c < 29; c++) {
        seed = seed * 1664525u + 1013904223u;
        setBit(r, c, ((seed >> 24) & 1u) != 0);
      }
    }
    for (int i = 0; i < 29; i++) {
      setBit(6, i, (i & 1) == 0);
      setBit(i, 6, (i & 1) == 0);
    }
    auto finder = [&](int r0, int c0) {
      for (int dr = -1; dr <= 7; dr++)
        for (int dc = -1; dc <= 7; dc++) {
          int r = r0 + dr, c = c0 + dc;
          if (r < 0 || r >= 29 || c < 0 || c >= 29) continue;
          bool dark = (dr >= 0 && dr <= 6 && dc >= 0 && dc <= 6) &&
                      (dr == 0 || dr == 6 || dc == 0 || dc == 6 ||
                       (dr >= 2 && dr <= 4 && dc >= 2 && dc <= 4));
          setBit(r, c, dark);
        }
    };
    finder(0, 0);
    finder(0, 22);
    finder(22, 0);
    for (int dr = -2; dr <= 2; dr++)
      for (int dc = -2; dc <= 2; dc++)
        setBit(22 + dr, 22 + dc, abs(dr) == 2 || abs(dc) == 2 || (dr == 0 && dc == 0));
    UiState ui = {};
    renderShot(outDir, "pairing.png", s, ui, baseMs + 11000);
  }

  // 13. Wi-Fi setup hotspot screen
  if (!featuredOnly) {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 55);
    Snapshot s = {};
    s.state = NET_SETUP;
    strlcpy(s.setupAp, "Septena-Orb-3D06", sizeof(s.setupAp));
    strlcpy(s.setupPass, "4829-1703", sizeof(s.setupPass));
    UiState ui = {};
    renderShot(outDir, "setup.png", s, ui, baseMs + 12000);
  }

  // 14. Boot / joining Wi-Fi screen
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 56);
    Snapshot s = {};
    s.state = NET_CONNECTING;
    s.accent = simAccent565;
    UiState ui = {};
    renderShot(outDir, "boot.png", s, ui, baseMs + 13000);
  }

  // 15. Ambient Whisper (periodic daytime surfacing of one curated open task)
  {
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 10, 10);
    Snapshot s = makeBaseSnapshot();
    UiState ui = {};
    const uint32_t t = baseMs + 14000;
    strlcpy(ui.whisperId, "t03", sizeof(ui.whisperId));
    ui.whisperAt = t - 4000;  // steady dwell after smooth cross-fade
    renderShot(outDir, "whisper.png", s, ui, t);
  }

  // 16. Solar 24-hour day ring (optional synced calendar strip)
  {
    auto col565 = [](uint8_t r, uint8_t g, uint8_t b) -> uint16_t {
      return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    };
    simNowEpoch = makeUtcEpoch(2026, 11, 30, 11, 22);
    Snapshot s = makeBaseSnapshot();
    s.dayRing = true;
    s.dayBlocks[0] = {9 * 60, 10 * 60, simAccent565};
    s.dayBlocks[1] = {10 * 60 + 30, 12 * 60, col565(0x34, 0xC7, 0x59)};
    s.dayBlocks[2] = {13 * 60 + 30, 15 * 60, col565(0xFF, 0x9F, 0x0A)};
    s.dayBlocks[3] = {16 * 60, 17 * 60, col565(0xBF, 0x5A, 0xF2)};
    s.dayBlocks[4] = {19 * 60, 20 * 60 + 15, col565(0x34, 0xC7, 0x59)};
    s.dayBlockN = 5;
    UiState ui = {};
    renderShot(outDir, "day-ring.png", s, ui, baseMs + 15000);
  }

  return 0;
}
