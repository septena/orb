// Wi-Fi, the clock, sign-in, and the Septena Companion Snapshot API, on its
// own task so a slow network never stalls the face. See septena.h.
//
// Reference client of GET /v1/companion/snapshot (septena CD5 #979), paired
// with /v1/tasks/live (WebSocket revision nudge) and deliberate-gesture verb
// endpoints (ADR 0034, DO_SPEC §7). Zero hardcoded task rules or timezone.
#include "septena.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiMulti.h>
#include <base64.h>
#include <esp_heap_caps.h>
#include <stdlib.h>
#include <string.h>

#include "config.h"
#include "provision.h"
#include "root_ca.h"

#if __has_include("secrets.h")
#include "secrets.h"
#define HAS_SECRETS 1
#else
#define HAS_SECRETS 0
#endif

// ArduinoJson allocator that keeps documents in PSRAM.
struct PsramAllocator : ArduinoJson::Allocator {
  void *allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM); }
  void deallocate(void *p) override { heap_caps_free(p); }
  void *reallocate(void *p, size_t n) override {
    return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
  }
};
static PsramAllocator psram;

static Snapshot board;           // guarded by lock
static SemaphoreHandle_t lock;
static WiFiMulti *wifiMulti = nullptr;
static uint8_t knownCount = 0;
static volatile bool refreshAsked = false;
static volatile bool forceFullFetch = false;
static volatile bool setupToggle = false;
static bool everConnected = false;

// Configurable host (NVS "septena"/"host"), defaults to SEPTENA_HOST.
static String apiHost;
static String lastEtag;
static char appliedPosixTz[64] = "";

// Tasks completed on this orb today that may still be in flight.
static OrbTask *doneList = nullptr;   // MAX_TASKS, in PSRAM (netBegin)
static uint8_t doneCount = 0;
static char doneDay[11] = "";
// The day's fixed slot order, by task id (advent calendar).
static char slots[MAX_TASKS][16];
static uint8_t slotN = 0;

static OrbTask *psTasks() {
  return (OrbTask *)heap_caps_calloc(MAX_TASKS, sizeof(OrbTask), MALLOC_CAP_SPIRAM);
}

// Verbs waiting to be sent.
enum Verb : uint8_t { V_COMPLETE = 0, V_ACCEPT, V_SEND_BACK, V_ANSWER, V_DO_START, V_DO_STOP };
struct PendingVerb {
  Verb verb;
  char id[16];          // task id (or empty for V_DO_STOP)
  char sessionId[40];   // V_DO_START / V_DO_STOP
  char key[28];         // accept, send back: the hand-off the user saw
  char idemKey[40];     // Idempotency-Key (ADR 0050 §4)
  uint16_t turnSeq;     // answer
  uint8_t option;       // answer
};
static PendingVerb pending[8];
static uint8_t pendingCount = 0;

// ---------------- Session ----------------
static Preferences prefs;
static String refreshToken;
static String accessToken;
static uint32_t accessUntil = 0;

static WiFiClientSecure tls;

static void lockedBump() { board.seq++; }

static void setState(NetState s) {
  xSemaphoreTake(lock, portMAX_DELAY);
  if (board.state != s) { board.state = s; lockedBump(); }
  xSemaphoreGive(lock);
}

static void setError(const char *msg) {
  Serial.printf("error: %s\n", msg);
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(board.error, msg, sizeof(board.error));
  board.errorMs = millis();
  lockedBump();
  xSemaphoreGive(lock);
}

static uint16_t savedAccent565 = 0;

static void saveAccent(uint16_t c) {
  if (!c || c == savedAccent565) return;
  savedAccent565 = c;
  prefs.begin("septena", false);
  prefs.putUShort("accent", c);
  prefs.end();
}

static void saveRefresh(const String &t) {
  refreshToken = t;
  prefs.begin("septena", false);
  if (t.length()) prefs.putString("refresh", t);
  else prefs.remove("refresh");
  prefs.end();
}

static void makeId(char *out, size_t cap, const char *prefix) {
  uint8_t r[8];
  esp_fill_random(r, sizeof(r));
  snprintf(out, cap, "%s-%02x%02x%02x%02x%02x%02x%02x%02x",
           prefix, r[0], r[1], r[2], r[3], r[4], r[5], r[6], r[7]);
}

bool netSnapshot(Snapshot *out, uint32_t have) {
  xSemaphoreTake(lock, portMAX_DELAY);
  const bool changed = board.seq != have;
  if (changed) *out = board;
  xSemaphoreGive(lock);
  return changed;
}

void netRefreshNow() {
  forceFullFetch = true;
  refreshAsked = true;
}
void netToggleSetup() { setupToggle = true; }

static void queueVerb(Verb verb, const char *id, const char *sessionId,
                      const ReviewItem *r, uint8_t option) {
  if (pendingCount >= 8) return;
  PendingVerb &p = pending[pendingCount++];
  memset(&p, 0, sizeof(p));
  p.verb = verb;
  if (id) strlcpy(p.id, id, sizeof(p.id));
  if (sessionId) strlcpy(p.sessionId, sessionId, sizeof(p.sessionId));
  if (r) { strlcpy(p.key, r->key, sizeof(p.key)); p.turnSeq = r->turnSeq; }
  p.option = option;
  makeId(p.idemKey, sizeof(p.idemKey), "orb");
}

// The waiting item of a task, not handled yet. Call with the lock held.
static ReviewItem *waiting(const char *id) {
  for (uint8_t i = 0; i < board.reviewN; i++)
    if (strcmp(board.review[i].t.id, id) == 0 && board.review[i].handled == HANDLED_NO) return &board.review[i];
  return nullptr;
}

static void setHandled(ReviewItem &r, Handled h) {
  r.handled = h;
  r.t.done = h != HANDLED_NO;
}

void netComplete(const char *id) {
  xSemaphoreTake(lock, portMAX_DELAY);
  bool found = false;
  for (uint8_t i = 0; i < board.count; i++) {
    OrbTask &t = board.tasks[i];
    if (strcmp(t.id, id) != 0 || t.done) continue;
    t.done = true;
    t.working = false;
    t.workedOnToday = false;
    if (doneCount < MAX_TASKS) doneList[doneCount++] = t;
    board.doneTodayCount++;
    if (board.openTotal) board.openTotal--;
    found = true;
    break;
  }
  if (board.doing.active && strcmp(board.doing.taskId, id) == 0) {
    board.doing.active = false;
    found = true;
  }
  // A Review task need not be on Today.
  ReviewItem *r = waiting(id);
  const bool accept = r && !r->question;
  if (accept) { setHandled(*r, HANDLED_ACCEPTED); found = true; }
  if (found) { queueVerb(accept ? V_ACCEPT : V_COMPLETE, id, nullptr, accept ? r : nullptr, 0); lockedBump(); }
  xSemaphoreGive(lock);
}

void netSendBack(const char *id) {
  xSemaphoreTake(lock, portMAX_DELAY);
  ReviewItem *r = waiting(id);
  if (r && !r->question) {
    setHandled(*r, HANDLED_SENT_BACK);
    queueVerb(V_SEND_BACK, id, nullptr, r, 0);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

void netAnswer(const char *id, uint8_t option) {
  xSemaphoreTake(lock, portMAX_DELAY);
  ReviewItem *r = waiting(id);
  if (r && r->question && option < r->optionN) {
    setHandled(*r, HANDLED_ANSWERED);
    queueVerb(V_ANSWER, id, nullptr, r, option);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

void netStartDo(const char *id) {
  xSemaphoreTake(lock, portMAX_DELAY);
  const OrbTask *target = nullptr;
  for (uint8_t i = 0; i < board.count; i++) {
    if (strcmp(board.tasks[i].id, id) == 0 && !board.tasks[i].done) {
      target = &board.tasks[i];
      break;
    }
  }
  if (target) {
    char sid[40];
    makeId(sid, sizeof(sid), "do");
    board.doing.active = true;
    strlcpy(board.doing.sessionId, sid, sizeof(board.doing.sessionId));
    strlcpy(board.doing.taskId, target->id, sizeof(board.doing.taskId));
    strlcpy(board.doing.title, target->title, sizeof(board.doing.title));
    board.doing.startedEpoch = (int64_t)time(nullptr) + board.doing.clockSkewSec;
    board.doing.plannedMinutes = 0;
    queueVerb(V_DO_START, target->id, sid, nullptr, 0);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

void netStopDo(const char *sessionId) {
  xSemaphoreTake(lock, portMAX_DELAY);
  if (board.doing.active && strcmp(board.doing.sessionId, sessionId) == 0) {
    for (uint8_t i = 0; i < board.count; i++) {
      if (strcmp(board.tasks[i].id, board.doing.taskId) == 0 && !board.tasks[i].done) {
        board.tasks[i].workedOnToday = true;
        break;
      }
    }
    board.doing.active = false;
    queueVerb(V_DO_STOP, "", sessionId, nullptr, 0);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

// ---------------- Time helpers ----------------

// Howard Hinnant's civil-to-days algorithm; converts ISO-8601 UTC
// "YYYY-MM-DDTHH:MM:SS..." to Unix epoch seconds without relying on timegm().
static int64_t parseIsoUtc(const char *iso) {
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
  if (!iso || sscanf(iso, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &s) < 6) return 0;
  y -= mo <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  const int64_t days = era * 146097 + doe - 719468;
  return days * 86400LL + h * 3600LL + mi * 60LL + s;
}

static void parseHHMM(const char *hhmm, uint8_t &h, uint8_t &m) {
  int hh = 0, mm = 0;
  if (hhmm && sscanf(hhmm, "%d:%d", &hh, &mm) == 2 && hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59) {
    h = (uint8_t)hh;
    m = (uint8_t)mm;
  }
}

static void applyPosixTz(const char *posix) {
  if (!posix || !posix[0] || strcmp(appliedPosixTz, posix) == 0) return;
  strlcpy(appliedPosixTz, posix, sizeof(appliedPosixTz));
  setenv("TZ", appliedPosixTz, 1);
  tzset();
  Serial.printf("tz: applied %s\n", appliedPosixTz);
}

// ---------------- HTTP ----------------

class BodyBuffer : public Stream {
 public:
  ~BodyBuffer() { heap_caps_free(data); }
  size_t write(uint8_t c) override { return write(&c, 1); }
  size_t write(const uint8_t *b, size_t n) override {
    if (len + n + 1 > cap) {
      size_t want = cap ? cap * 2 : 16384;
      while (want < len + n + 1) want *= 2;
      if (want > MAX_BODY) return 0;
      char *p = (char *)heap_caps_realloc(data, want, MALLOC_CAP_SPIRAM);
      if (!p) return 0;
      data = p;
      cap = want;
    }
    memcpy(data + len, b, n);
    len += n;
    data[len] = 0;
    return n;
  }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
  char *data = nullptr;
  size_t len = 0, cap = 0;

 private:
  static const size_t MAX_BODY = 1024 * 1024;
};

static const char *COLLECTED_HEADERS[] = {"ETag"};

static int apiOnce(const char *method, const String &path, const String &body, bool auth,
                   JsonDocument *out, JsonDocument *filter,
                   const char *ifNoneMatch = nullptr, String *outEtag = nullptr,
                   const char *idempotencyKey = nullptr) {
  static HTTPClient http;
  http.setReuse(true);
  http.setTimeout(15000);
  if (!http.begin(tls, apiHost, 443, path, true)) return -1;
  http.collectHeaders(COLLECTED_HEADERS, 1);
  http.addHeader("X-Septena-Client", SEPTENA_CLIENT);
  if (ifNoneMatch && ifNoneMatch[0]) http.addHeader("If-None-Match", ifNoneMatch);
  if (idempotencyKey && idempotencyKey[0]) http.addHeader("Idempotency-Key", idempotencyKey);
  if (body.length()) http.addHeader("Content-Type", "application/json");
  if (auth) http.addHeader("Authorization", "Bearer " + accessToken);
  int code = http.sendRequest(method, (uint8_t *)body.c_str(), body.length());
  if (code > 0) {
    if (outEtag) {
      String et = http.header("ETag");
      if (et.length()) *outEtag = et;
    }
    if (code != 304) {
      BodyBuffer buf;
      const int expect = http.getSize();
      const int got = http.writeToStream(&buf);
      if (got < 0 || (expect > 0 && (size_t)expect != buf.len)) {
        Serial.printf("http %s: body %d, expected %d, kept %u\n", path.c_str(), got, expect, (unsigned)buf.len);
        if (code >= 200 && code < 300 && out) code = -2;
        tls.stop();
      } else if (out && buf.len) {
        DeserializationError e = filter
            ? deserializeJson(*out, (const char *)buf.data, buf.len, DeserializationOption::Filter(*filter))
            : deserializeJson(*out, (const char *)buf.data, buf.len);
        if (e && code >= 200 && code < 300) {
          Serial.printf("json %s: %s, %u bytes\n", path.c_str(), e.c_str(), (unsigned)buf.len);
          code = -2;
          tls.stop();
        }
      }
    }
  }
  http.end();
  return code;
}

static int api(const char *method, const String &path, const String &body, bool auth,
               JsonDocument *out, JsonDocument *filter = nullptr,
               const char *ifNoneMatch = nullptr, String *outEtag = nullptr,
               const char *idempotencyKey = nullptr) {
  int code = apiOnce(method, path, body, auth, out, filter, ifNoneMatch, outEtag, idempotencyKey);
  const bool rotates = path == "/v1/auth/refresh";
  if (code < 0 && !(rotates && code == -2)) {
    Serial.printf("http %s %s: %d, again\n", method, path.c_str(), code);
    tls.stop();
    if (out) out->clear();
    code = apiOnce(method, path, body, auth, out, filter, ifNoneMatch, outEtag, idempotencyKey);
    if (code < 0) Serial.printf("http %s %s: %d\n", method, path.c_str(), code);
  }
  return code;
}

enum Access : uint8_t { ACCESS_OK, ACCESS_SIGNED_OUT, ACCESS_NET };

static void takeSession(JsonDocument &d) {
  const char *r = d["refreshToken"] | "";
  if (r[0]) saveRefresh(String(r));
  accessToken = String((const char *)(d["accessToken"] | ""));
  const uint32_t ttl = d["expiresIn"] | 3600;
  accessUntil = millis() + (ttl > 120 ? ttl - 60 : ttl) * 1000UL;
}

static Access ensureAccess() {
  if (accessToken.length() && (int32_t)(accessUntil - millis()) > 0) return ACCESS_OK;
  if (!refreshToken.length()) return ACCESS_SIGNED_OUT;
  JsonDocument req;
  req["refreshToken"] = refreshToken;
  String body;
  serializeJson(req, body);
  JsonDocument d(&psram);
  const int code = api("POST", "/v1/auth/refresh", body, false, &d);
  if (code == 200) {
    takeSession(d);
    Serial.println("auth: refreshed");
    return accessToken.length() ? ACCESS_OK : ACCESS_NET;
  }
  if (code == 401 || code == 400) {
    Serial.printf("auth: refresh refused (%d), signing out\n", code);
    saveRefresh("");
    accessToken = "";
    return ACCESS_SIGNED_OUT;
  }
  return ACCESS_NET;
}

static int authed(const char *method, const String &path, const String &body,
                  JsonDocument *out, JsonDocument *filter = nullptr,
                  const char *ifNoneMatch = nullptr, String *outEtag = nullptr,
                  const char *idempotencyKey = nullptr) {
  Access a = ensureAccess();
  if (a == ACCESS_SIGNED_OUT) return 401;
  if (a == ACCESS_NET) return -1;
  int code = api(method, path, body, true, out, filter, ifNoneMatch, outEtag, idempotencyKey);
  if (code == 401) {
    accessToken = "";
    a = ensureAccess();
    if (a == ACCESS_SIGNED_OUT) return 401;
    if (a == ACCESS_NET) return -1;
    if (out) out->clear();
    code = api(method, path, body, true, out, filter, ifNoneMatch, outEtag, idempotencyKey);
  }
  return code;
}

// ---------------- Sign-in by code ----------------

static String pollSecret;
static char pairCode[16] = "";
static uint32_t pairUntil = 0, nextPoll = 0, pollEvery = 3000;

static void clearPairing() {
  pairCode[0] = 0;
  pollSecret = "";
  xSemaphoreTake(lock, portMAX_DELAY);
  board.pairCode[0] = 0;
  board.pairQrSize = 0;
  memset(board.pairQrBits, 0, sizeof(board.pairQrBits));
  lockedBump();
  xSemaphoreGive(lock);
}

static void pairStep() {
  const uint32_t ms = millis();
  if (!pairCode[0] || (int32_t)(ms - pairUntil) >= 0) {
    JsonDocument req;
    req["clientName"] = SEPTENA_CLIENT;
    String body;
    serializeJson(req, body);
    JsonDocument d(&psram);
    const int code = api("POST", "/v1/auth/device/start", body, false, &d);
    if (code != 200) {
      setError("Could not reach Septena");
      vTaskDelay(pdMS_TO_TICKS(5000));
      return;
    }
    strlcpy(pairCode, d["code"] | "", sizeof(pairCode));
    pollSecret = String((const char *)(d["pollSecret"] | ""));
    pairUntil = ms + (uint32_t)(d["expiresIn"] | 600) * 1000UL;
    pollEvery = (uint32_t)(d["interval"] | 3) * 1000UL;
    nextPoll = ms + pollEvery;
    const uint8_t qsz = d["qr"]["size"] | 0;
    const char *qmod = d["qr"]["modules"] | "";
    Serial.printf("pair: code %s (qr %ux%u)\n", pairCode, qsz, qsz);
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(board.pairCode, pairCode, sizeof(board.pairCode));
    board.pairQrSize = 0;
    memset(board.pairQrBits, 0, sizeof(board.pairQrBits));
    if (qsz >= 21 && qsz <= 41 && strlen(qmod) >= (size_t)qsz * qsz) {
      board.pairQrSize = qsz;
      const size_t total = (size_t)qsz * qsz;
      for (size_t idx = 0; idx < total; idx++) {
        if (qmod[idx] == '1') board.pairQrBits[idx >> 3] |= (uint8_t)(1u << (idx & 7));
      }
    }
    board.state = NET_PAIRING;
    lockedBump();
    xSemaphoreGive(lock);
    return;
  }
  if ((int32_t)(ms - nextPoll) < 0) return;
  nextPoll = ms + pollEvery;
  JsonDocument req;
  req["code"] = pairCode;
  req["pollSecret"] = pollSecret;
  String body;
  serializeJson(req, body);
  JsonDocument d(&psram);
  const int code = api("POST", "/v1/auth/device/poll", body, false, &d);
  if (code == 202) return;
  if (code == 410) {
    Serial.println("pair: code expired");
    clearPairing();
    return;
  }
  if (code == 200) {
    takeSession(d);
    Serial.println("pair: signed in");
    clearPairing();
    setState(NET_READY);
    lastEtag = "";
    refreshAsked = true;
  }
}

// ---------------- Snapshot parsing ----------------

static DueState parseDueState(const char *s) {
  if (!s) return DUE_NONE;
  if (strcmp(s, "past") == 0) return DUE_PAST;
  if (strcmp(s, "today") == 0) return DUE_TODAY;
  if (strcmp(s, "soon") == 0) return DUE_SOON;
  return DUE_NONE;
}

// Agent suggestions (proposals). The snapshot has no proposal flag yet, so
// the orb remembers which tasks an agent added (the `added` events, kept for
// 24 hours by the server) and draws an open one that is still in the Inbox
// as a proposal. Once the server sends `proposal` on todayItems, its answer
// wins and the local guess is off.
static bool proposalFromServer = false;
static const uint8_t ID_RING = 48;
struct IdRing {
  char ids[ID_RING][16];
  uint8_t next;
  bool has(const char *id) const {
    if (!id[0]) return false;
    for (uint8_t i = 0; i < ID_RING; i++) if (strcmp(ids[i], id) == 0) return true;
    return false;
  }
  void add(const char *id) {
    if (!id[0] || has(id)) return;
    strlcpy(ids[next], id, sizeof(ids[0]));
    next = (uint8_t)((next + 1) % ID_RING);
  }
};
static IdRing agentAdded = {};   // tasks an agent created
static IdRing addedShown = {};   // tasks whose `added` event was seen (one pulse per task)

static void fillTodayItem(OrbTask &t, JsonObject o) {
  memset(&t, 0, sizeof(t));
  strlcpy(t.id, o["id"] | "", sizeof(t.id));
  strlcpy(t.title, o["title"] | "", sizeof(t.title));
  strlcpy(t.area, o["area"] | "", sizeof(t.area));
  strlcpy(t.areaEmoji, o["areaEmoji"] | "", sizeof(t.areaEmoji));
  strlcpy(t.deadline, o["deadline"] | "", sizeof(t.deadline));
  strlcpy(t.waitingOn, o["waitingOn"] | "", sizeof(t.waitingOn));
  t.days = o["daysOnToday"] | 0;
  t.dueState = parseDueState(o["dueState"] | "none");
  t.done = strcmp(o["status"] | "open", "done") == 0;
  t.starred = o["starred"] | false;
  t.inbox = (o["inbox"] | false) || (!t.done && !t.area[0]);
  t.stuck = o["stuck"] | false;
  t.working = o["working"] | false;
  t.workedOnToday = o["workedOnToday"] | false;
  t.review = o["review"] | false;
  if (o["proposal"].is<bool>()) {
    proposalFromServer = true;
    t.proposal = o["proposal"].as<bool>();
  }
}

// Advent calendar slot merge: keeps each task's ring slot stable all day.
static uint8_t mergeSlots(char (*slotIds)[16], uint8_t &slotCount, uint8_t max,
                          const OrbTask *done, uint8_t doneN,
                          const OrbTask *open, uint8_t openN, OrbTask *out) {
  uint8_t n = 0;
  auto findOpen = [&](const char *id) -> int16_t {
    for (uint8_t i = 0; i < openN; i++) if (strcmp(open[i].id, id) == 0) return i;
    return -1;
  };
  auto findDone = [&](const char *id) -> int16_t {
    for (uint8_t i = 0; i < doneN; i++) if (strcmp(done[i].id, id) == 0) return i;
    return -1;
  };
  auto inOut = [&](const char *id) -> bool {
    for (uint8_t i = 0; i < n; i++) if (strcmp(out[i].id, id) == 0) return true;
    return false;
  };
  for (uint8_t i = 0; i < doneN && n < max; i++) {
    bool slotted = false;
    for (uint8_t k = 0; k < slotCount; k++) if (strcmp(slotIds[k], done[i].id) == 0) slotted = true;
    if (!slotted) { out[n] = done[i]; out[n].done = true; n++; }
  }
  for (uint8_t k = 0; k < slotCount && n < max; k++) {
    const int16_t d = findDone(slotIds[k]);
    if (d >= 0) {
      if (!inOut(slotIds[k])) { out[n] = done[d]; out[n].done = true; n++; }
      continue;
    }
    const int16_t o = findOpen(slotIds[k]);
    if (o >= 0) out[n++] = open[o];
  }
  for (uint8_t i = 0; i < openN && n < max; i++) {
    if (findDone(open[i].id) >= 0 || inOut(open[i].id)) continue;
    int16_t at = -1;
    for (int16_t p = (int16_t)i - 1; p >= 0 && at < 0; p--)
      for (uint8_t k = 0; k < n; k++) if (strcmp(out[k].id, open[p].id) == 0) { at = k; break; }
    const uint8_t pos = (uint8_t)(at + 1);
    memmove(&out[pos + 1], &out[pos], sizeof(OrbTask) * (n - pos));
    out[pos] = open[i];
    n++;
  }
  slotCount = n;
  for (uint8_t i = 0; i < n; i++) strlcpy(slotIds[i], out[i].id, 16);
  return n;
}

// ---------------- Arrivals ----------------

static const uint8_t MAX_KEYS = 32;
struct WaitKey { char key[48]; char id[16]; bool question; };

static void noteWaiting(const WaitKey *list, uint8_t listN) {
  static WaitKey *seen = nullptr;
  static uint8_t seenN = 0;
  static bool baseline = false;
  if (!seen) seen = (WaitKey *)heap_caps_calloc(MAX_KEYS, sizeof(WaitKey), MALLOC_CAP_SPIRAM);
  if (!seen) return;
  uint8_t fresh = 0;
  const WaitKey *newest = nullptr;
  for (uint8_t i = 0; baseline && i < listN; i++) {
    bool known = false;
    for (uint8_t k = 0; k < seenN; k++) if (strcmp(seen[k].key, list[i].key) == 0) { known = true; break; }
    if (known) continue;
    if (!newest) newest = &list[i];
    fresh++;
  }
  memcpy(seen, list, sizeof(WaitKey) * listN);
  seenN = listN;
  baseline = true;
  if (!fresh) return;
  board.reviewNew.seq++;
  board.reviewNew.n = fresh;
  board.reviewNew.question = newest->question;
  strlcpy(board.reviewNew.id, newest->id, sizeof(board.reviewNew.id));
  Serial.printf("arrived: %u waiting, %s first\n", fresh, newest->question ? "a question" : "a review");
}

static bool fetchSnapshot() {
  static bool eventBaseline = false;
  static uint32_t lastEventRev = 0;

  String path = "/v1/companion/snapshot?include=week";
  if (eventBaseline && lastEventRev > 0) {
    path += "&sinceRev=" + String(lastEventRev);
  }

  String newEtag;
  const char *inm = forceFullFetch ? nullptr : (lastEtag.length() ? lastEtag.c_str() : nullptr);
  forceFullFetch = false;

  JsonDocument doc(&psram);
  const int code = authed("GET", path, "", &doc, nullptr, inm, &newEtag);
  if (code == 401) { setState(NET_PAIRING); return false; }
  if (code == 304) {
    xSemaphoreTake(lock, portMAX_DELAY);
    board.fetchedMs = millis();
    board.state = NET_READY;
    lockedBump();
    xSemaphoreGive(lock);
    return true;
  }
  if (code != 200) { setError("Could not load snapshot"); return false; }
  if (newEtag.length()) lastEtag = newEtag;

  const char *day = doc["today"] | "";
  const uint32_t rev = doc["revision"] | 0;

  // Apply account timezone, wrap-up time, quiet hours, and accent from server.
  JsonObject acct = doc["account"];
  applyPosixTz(acct["posixTz"] | "");
  uint8_t drH = 18, drM = 0, qFrom = NIGHT_FROM_H, qTo = NIGHT_TO_H, qDummy = 0;
  parseHHMM(acct["dailyReviewTime"] | "18:00", drH, drM);
  parseHHMM(acct["quietHours"]["from"] | "23:00", qFrom, qDummy);
  parseHHMM(acct["quietHours"]["to"] | "07:00", qTo, qDummy);

  // Use the account's synced dark-mode accent; tone Colorful's raw #0A84FF
  // down to a calmer OLED blue (#3B7FD6) on pure-black AMOLED.
  const char *accent = acct["accent"]["dark"] | "";
  if (strcmp(acct["accent"]["id"] | "", "colorful") == 0) accent = BRAND_ACCENT;
  uint16_t accent565 = board.accent;
  if (strlen(accent) == 7 && accent[0] == '#') {
    const uint32_t v = strtoul(accent + 1, nullptr, 16);
    const uint8_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
    accent565 = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
  }

  // Split server todayItems into open and done arrays for stable advent-calendar slotting.
  static OrbTask *open = psTasks();
  static OrbTask *serverDone = psTasks();
  static OrbTask *done = psTasks();
  static OrbTask *fresh = psTasks();
  uint8_t openN = 0, serverDoneN = 0;

  for (JsonObject o : doc["todayItems"].as<JsonArray>()) {
    const bool isDone = strcmp(o["status"] | "open", "done") == 0;
    if (isDone) {
      if (serverDoneN < MAX_TASKS) fillTodayItem(serverDone[serverDoneN++], o);
    } else {
      if (openN < MAX_TASKS) fillTodayItem(open[openN++], o);
    }
  }

  if (strcmp(day, doneDay) != 0) {
    xSemaphoreTake(lock, portMAX_DELAY);
    doneCount = 0;
    slotN = 0;
    xSemaphoreGive(lock);
    strlcpy(doneDay, day, sizeof(doneDay));
  }

  // Parse active Do session (DO_SPEC §7).
  DoingState newDoing = {};
  if (!doc["doing"].isNull()) {
    JsonObject dj = doc["doing"];
    const char *sid = dj["sessionId"] | "";
    if (sid[0]) {
      newDoing.active = true;
      strlcpy(newDoing.sessionId, sid, sizeof(newDoing.sessionId));
      strlcpy(newDoing.taskId, dj["taskId"] | "", sizeof(newDoing.taskId));
      strlcpy(newDoing.title, dj["title"] | "", sizeof(newDoing.title));
      newDoing.startedEpoch = parseIsoUtc(dj["startedAt"] | "");
      newDoing.plannedMinutes = dj["plannedMinutes"] | 0;
      const int64_t srvNow = parseIsoUtc(dj["now"] | (doc["now"] | ""));
      if (srvNow > 0) newDoing.clockSkewSec = (int32_t)(srvNow - (int64_t)time(nullptr));
    }
  }

  // Parse witness events (`let_go`, `added`). Baseline on first fetch announces nothing.
  // The server's `added` seq is the task's current revision, so an edit to a
  // task added in the last 24 hours (or accepting a suggestion) sends the
  // event again: `addedShown` keeps that to one announcement per task.
  for (JsonObject ev : doc["events"].as<JsonArray>()) {
    if (strcmp(ev["kind"] | "", "added") != 0) continue;
    if (strcmp(ev["actor"] | "", "agent") == 0) agentAdded.add(ev["taskId"] | "");
  }
  if (!proposalFromServer)
    for (uint8_t i = 0; i < openN; i++) open[i].proposal = open[i].inbox && agentAdded.has(open[i].id);
  auto openProposal = [&](const char *id) -> bool {
    for (uint8_t i = 0; i < openN; i++) if (strcmp(open[i].id, id) == 0) return open[i].proposal;
    return false;
  };

  uint8_t addedN = 0, letGoN = 0, proposalN = 0;
  bool oneAgent = true, oneProposer = true;
  char addTitle[112] = "", addWho[28] = "", letGoTitle[112] = "";
  char propTitle[112] = "", propWho[28] = "";
  uint32_t maxEvRev = lastEventRev;

  for (JsonObject ev : doc["events"].as<JsonArray>()) {
    const uint32_t seq = ev["seq"] | 0;
    if (seq > maxEvRev) maxEvRev = seq;
    const char *kind = ev["kind"] | "";
    const char *taskId = ev["taskId"] | "";
    const bool fresh = eventBaseline && seq > lastEventRev;
    if (strcmp(kind, "added") == 0) {
      const bool again = addedShown.has(taskId);
      addedShown.add(taskId);
      if (!fresh || again) continue;
      const bool agent = strcmp(ev["actor"] | "", "agent") == 0;
      const char *name = agent ? (ev["actorName"] | "Claude") : "";
      if (!addedN) {
        strlcpy(addTitle, ev["title"] | "", sizeof(addTitle));
        strlcpy(addWho, name, sizeof(addWho));
      } else if (strncmp(addWho, name, sizeof(addWho) - 1) != 0) {
        oneAgent = false;
      }
      addedN++;
      if (agent && openProposal(taskId)) {
        if (!proposalN) {
          strlcpy(propTitle, ev["title"] | "", sizeof(propTitle));
          strlcpy(propWho, name, sizeof(propWho));
        } else if (strncmp(propWho, name, sizeof(propWho) - 1) != 0) {
          oneProposer = false;
        }
        proposalN++;
      }
    } else if (strcmp(kind, "let_go") == 0) {
      if (!fresh) continue;
      if (!letGoN) strlcpy(letGoTitle, ev["title"] | "", sizeof(letGoTitle));
      letGoN++;
    }
  }
  eventBaseline = true;
  if (rev > maxEvRev) maxEvRev = rev;
  lastEventRev = maxEvRev;

  xSemaphoreTake(lock, portMAX_DELAY);

  // Done = server's done-today list plus completions from this orb still in flight.
  // Open tasks take priority within the 36-tile ring cap so completed tasks never
  // crowd out open tasks on busy days.
  const uint8_t doneCap = openN < MAX_TASKS ? (uint8_t)(MAX_TASKS - openN) : 0;
  uint8_t doneN = 0;
  for (uint8_t i = 0; i < serverDoneN && doneN < doneCap; i++) done[doneN++] = serverDone[i];
  for (uint8_t i = 0; i < doneCount && doneN < doneCap; i++) {
    bool known = false;
    for (uint8_t k = 0; k < serverDoneN; k++) if (strcmp(serverDone[k].id, doneList[i].id) == 0) known = true;
    if (!known) { done[doneN] = doneList[i]; done[doneN].done = true; doneN++; }
  }

  const uint8_t mergedN = mergeSlots(slots, slotN, MAX_TASKS, done, doneN, open, openN, fresh);
  memcpy(board.tasks, fresh, sizeof(OrbTask) * mergedN);
  board.count = mergedN;
  board.doneKnown = true;

  JsonObject sum = doc["summary"];
  board.openTotal = sum["openCount"] | openN;
  board.doneTodayCount = sum["doneTodayCount"] | doneN;
  board.letGoTodayCount = sum["letGoTodayCount"] | 0;
  board.reviewCount = sum["reviewCount"] | 0;
  board.questionCount = sum["questionCount"] | 0;
  board.workingCount = sum["workingCount"] | 0;
  board.dueTodayCount = sum["dueTodayCount"] | 0;
  board.pastDueCount = sum["pastDueCount"] | 0;

  // Keep optimistic Do state if a Do verb is still queued in flight.
  bool doInFlight = false;
  for (uint8_t i = 0; i < pendingCount; i++)
    if (pending[i].verb == V_DO_START || pending[i].verb == V_DO_STOP) doInFlight = true;
  if (!doInFlight) board.doing = newDoing;

  // Attention queue (Questions first, then Finished work).
  static ReviewItem *was = (ReviewItem *)heap_caps_calloc(MAX_REVIEW, sizeof(ReviewItem), MALLOC_CAP_SPIRAM);
  static WaitKey *keys = (WaitKey *)heap_caps_calloc(MAX_KEYS, sizeof(WaitKey), MALLOC_CAP_SPIRAM);
  const uint8_t wasN = board.reviewN;
  if (was) memcpy(was, board.review, sizeof(ReviewItem) * wasN);
  uint8_t keyN = 0;
  board.reviewN = 0;

  for (JsonObject a : doc["attention"].as<JsonArray>()) {
    const bool question = strcmp(a["kind"] | "", "question") == 0;
    const char *id = a["taskId"] | "";
    const char *evKey = a["eventKey"] | "";
    if (keys && keyN < MAX_KEYS) {
      WaitKey &w = keys[keyN++];
      strlcpy(w.id, id, sizeof(w.id));
      strlcpy(w.key, evKey, sizeof(w.key));
      w.question = question;
    }
    if (board.reviewN >= MAX_REVIEW) continue;
    ReviewItem &ri = board.review[board.reviewN++];
    memset(&ri, 0, sizeof(ri));
    strlcpy(ri.t.id, id, sizeof(ri.t.id));
    strlcpy(ri.t.title, a["title"] | "", sizeof(ri.t.title));
    ri.t.review = true;
    ri.question = question;
    strlcpy(ri.note, a["prompt"] | "", sizeof(ri.note));
    strlcpy(ri.key, a["reviewAt"] | "", sizeof(ri.key));
    strlcpy(ri.eventKey, evKey, sizeof(ri.eventKey));
    ri.turnSeq = a["turnSeq"] | 0;
    ri.moreOptions = a["moreOptions"] | false;
    if (question) {
      for (JsonVariant v : a["options"].as<JsonArray>()) {
        if (ri.optionN >= MAX_OPTIONS) { ri.moreOptions = true; break; }
        strlcpy(ri.options[ri.optionN++], v | "", sizeof(ri.options[0]));
      }
    }
    if (was) {
      for (uint8_t k = 0; k < wasN; k++)
        if (strcmp(was[k].eventKey, ri.eventKey) == 0) setHandled(ri, was[k].handled);
    }
  }
  if (keys) noteWaiting(keys, keyN);

  if (addedN) {
    board.addedNew.seq++;
    board.addedNew.n = addedN;
    strlcpy(board.addedNew.title, addTitle, sizeof(board.addedNew.title));
    strlcpy(board.addedNew.who, oneAgent ? addWho : "", sizeof(board.addedNew.who));
    board.addedNew.proposal = proposalN > 0;
    if (proposalN) {
      // One pulse for the batch: the newest suggestion leads, the rest are "and N more".
      strlcpy(board.addedNew.title, propTitle, sizeof(board.addedNew.title));
      strlcpy(board.addedNew.who, oneProposer ? propWho : "", sizeof(board.addedNew.who));
    }
  }
  if (letGoN) {
    board.letGoNew.seq++;
    board.letGoNew.n = letGoN;
    strlcpy(board.letGoNew.title, letGoTitle, sizeof(board.letGoNew.title));
  }

  // Week ahead from the same single response.
  if (doc["week"].is<JsonArray>()) {
    uint8_t k = 0;
    for (JsonObject w : doc["week"].as<JsonArray>()) {
      if (k >= 7) break;
      WeekDay &wd = board.week[k++];
      memset(&wd, 0, sizeof(wd));
      strlcpy(wd.date, w["date"] | "", sizeof(wd.date));
      wd.count = w["count"] | 0;
      wd.due = w["due"] | false;
      for (JsonVariant t : w["titles"].as<JsonArray>()) {
        if (wd.titleN >= MAX_WEEK_TITLES) break;
        strlcpy(wd.titles[wd.titleN++], t | "", sizeof(wd.titles[0]));
      }
    }
    board.weekValid = k == 7;
  }

  board.accent = accent565;
  board.dailyReviewH = drH;
  board.dailyReviewM = drM;
  board.quietFromH = qFrom;
  board.quietToH = qTo;
  board.revision = rev;
  strlcpy(board.today, day, sizeof(board.today));
  board.fetchedMs = millis();
  board.state = NET_READY;
  lockedBump();
  xSemaphoreGive(lock);

  saveAccent(accent565);

  Serial.printf("snapshot rev %lu (%s): %u open, %u done, %u let go, %u working, %u rev, %u q%s\n",
                (unsigned long)rev, day, board.openTotal, board.doneTodayCount,
                board.letGoTodayCount, board.workingCount, board.reviewCount, board.questionCount,
                newDoing.active ? ", DOING" : "");
  return true;
}

// ---------------- Pending writes ----------------

static void sendPending() {
  PendingVerb p;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!pendingCount) { xSemaphoreGive(lock); return; }
  p = pending[0];
  xSemaphoreGive(lock);

  String path;
  String body;
  JsonDocument req;
  req.to<JsonObject>();

  switch (p.verb) {
    case V_COMPLETE:
      path = String("/v1/tasks/") + p.id + "/complete";
      break;
    case V_ACCEPT:
      path = String("/v1/tasks/") + p.id + "/accept";
      if (p.key[0]) req["reviewAt"] = (const char *)p.key;
      serializeJson(req, body);
      break;
    case V_SEND_BACK:
      path = String("/v1/tasks/") + p.id + "/send_back";
      if (p.key[0]) req["reviewAt"] = (const char *)p.key;
      serializeJson(req, body);
      break;
    case V_ANSWER:
      path = String("/v1/tasks/") + p.id + "/answer";
      req["option"] = p.option;
      req["inReplyTo"] = p.turnSeq;
      serializeJson(req, body);
      break;
    case V_DO_START:
      path = String("/v1/tasks/") + p.id + "/do";
      req["sessionId"] = (const char *)p.sessionId;
      serializeJson(req, body);
      break;
    case V_DO_STOP:
      path = String("/v1/tasks/do/") + p.sessionId + "/stop";
      serializeJson(req, body);
      break;
  }

  const int code = authed("POST", path, body, nullptr, nullptr, nullptr, nullptr, p.idemKey);
  const bool ok = code >= 200 && code < 300;
  if (!ok && code < 0) { vTaskDelay(pdMS_TO_TICKS(2000)); return; }

  xSemaphoreTake(lock, portMAX_DELAY);
  memmove(&pending[0], &pending[1], sizeof(pending[0]) * (pendingCount - 1));
  pendingCount--;
  if (!ok) {
    if (p.verb == V_COMPLETE || p.verb == V_ACCEPT) {
      for (uint8_t i = 0; i < doneCount; i++) {
        if (strcmp(doneList[i].id, p.id) != 0) continue;
        memmove(&doneList[i], &doneList[i + 1], sizeof(OrbTask) * (doneCount - i - 1));
        doneCount--;
        break;
      }
      for (uint8_t i = 0; i < board.count; i++)
        if (strcmp(board.tasks[i].id, p.id) == 0) board.tasks[i].done = false;
    }
    if (p.verb == V_DO_START && strcmp(board.doing.sessionId, p.sessionId) == 0) {
      board.doing.active = false;
    }
    for (uint8_t i = 0; i < board.reviewN; i++)
      if (strcmp(board.review[i].t.id, p.id) == 0) setHandled(board.review[i], HANDLED_NO);
    lockedBump();
  }
  xSemaphoreGive(lock);

  Serial.printf("verb %s: %d\n", path.c_str(), code);
  if (!ok) {
    setError(code == 401 ? "Signed out of Septena"
             : code == 422 && p.verb != V_COMPLETE ? "Already handled elsewhere"
                           : "Could not save. Try again.");
  }
  forceFullFetch = true;
  refreshAsked = true;
}

// ---------------- Live ----------------

static WiFiClientSecure liveTls;
static bool liveUp = false;
static uint32_t liveNext = 0, liveBackoff = 5000, livePingAt = 0, liveHeardAt = 0;
static const uint32_t LIVE_PING_MS = 30000, LIVE_DEAD_MS = 75000;
static const uint32_t LIVE_BACKOFF_MAX = 5 * 60 * 1000, LIVE_ABSENT_MS = 15 * 60 * 1000;

static void liveDown(const char *why, uint32_t retryIn) {
  if (liveUp) Serial.printf("live: down (%s)\n", why);
  liveTls.stop();
  liveUp = false;
  liveNext = millis() + retryIn;
}

static void liveFail(const char *why) {
  liveDown(why, liveBackoff);
  liveBackoff = liveBackoff * 2 > LIVE_BACKOFF_MAX ? LIVE_BACKOFF_MAX : liveBackoff * 2;
}

static bool liveSend(uint8_t opcode, const uint8_t *data, uint8_t n) {
  if (n > 125) return false;
  uint8_t f[6 + 125];
  f[0] = 0x80 | opcode;
  f[1] = 0x80 | n;
  const uint32_t mask = esp_random();
  memcpy(f + 2, &mask, 4);
  for (uint8_t i = 0; i < n; i++) f[6 + i] = data[i] ^ f[2 + (i & 3)];
  return liveTls.write(f, 6 + n) == (size_t)(6 + n);
}

static bool liveRead(uint8_t *out, size_t n) {
  const uint32_t t0 = millis();
  size_t got = 0;
  while (got < n) {
    if (liveTls.available() > 0) {
      const int r = liveTls.read(out + got, n - got);
      if (r > 0) { got += r; continue; }
    }
    if (millis() - t0 > 2000 || !liveTls.connected()) return false;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  return true;
}

static void liveConnect() {
  if (ensureAccess() != ACCESS_OK) { liveNext = millis() + 30000; return; }
  liveTls.setCACert(SEPTENA_ROOT_CA);
  if (!liveTls.connect(apiHost.c_str(), 443, 8000)) { liveFail("connect"); return; }
  uint8_t key[16];
  esp_fill_random(key, sizeof(key));
  String req = "GET /v1/tasks/live HTTP/1.1\r\nHost: " + apiHost +
               "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
               "X-Septena-Client: " SEPTENA_CLIENT "\r\nSec-WebSocket-Key: ";
  req += base64::encode(key, sizeof(key)) + "\r\nAuthorization: Bearer " + accessToken + "\r\n\r\n";
  if (liveTls.write((const uint8_t *)req.c_str(), req.length()) != req.length()) { liveFail("write"); return; }
  char head[16] = "";
  uint16_t at = 0;
  uint32_t tail = 0;
  for (;;) {
    uint8_t c;
    if (at > 4096 || !liveRead(&c, 1)) { liveFail("head"); return; }
    if (at < sizeof(head) - 1) { head[at] = (char)c; head[at + 1] = 0; }
    at++;
    tail = tail << 8 | c;
    if (tail == 0x0D0A0D0A) break;
  }
  const int code = atoi(head + 9);
  if (code != 101) {
    Serial.printf("live: refused %d\n", code);
    if (code == 401) accessToken = "";
    liveDown("refused", code == 404 || code == 402 || code == 403 ? LIVE_ABSENT_MS : 60000);
    return;
  }
  liveUp = true;
  liveBackoff = 5000;
  liveHeardAt = livePingAt = millis();
  Serial.printf("live: up, heap %lu\n", (unsigned long)ESP.getFreeHeap());
}

static void liveStep() {
  static long lastRev = -1;
  const uint32_t ms = millis();
  if (!liveUp) {
    if ((int32_t)(ms - liveNext) >= 0) liveConnect();
    return;
  }
  while (liveTls.available() > 0) {
    uint8_t h[2];
    if (!liveRead(h, 2)) { liveFail("frame"); return; }
    uint32_t n = h[1] & 0x7F;
    if (n == 126) {
      uint8_t e[2];
      if (!liveRead(e, 2)) { liveFail("frame"); return; }
      n = e[0] << 8 | e[1];
    }
    uint8_t body[256];
    if ((h[1] & 0x80) || n >= sizeof(body)) { liveFail("frame size"); return; }
    if (n && !liveRead(body, n)) { liveFail("frame"); return; }
    body[n] = 0;
    liveHeardAt = millis();
    const uint8_t op = h[0] & 0x0F;
    if (op == 8) { liveFail("closed"); return; }
    if (op == 9) { liveSend(10, body, n < 125 ? n : 125); continue; }
    if (op != 1) continue;
    const char *r = strstr((const char *)body, "\"rev\":");
    if (!r) continue;
    const long rev = atol(r + 6);
    if (rev == lastRev) continue;
    lastRev = rev;
    refreshAsked = true;
  }
  if (!liveTls.connected()) { liveFail("lost"); return; }
  if (millis() - liveHeardAt > LIVE_DEAD_MS) { liveFail("silent"); return; }
  if (millis() - livePingAt > LIVE_PING_MS) {
    livePingAt = millis();
    if (!liveSend(1, (const uint8_t *)"ping", 4)) liveFail("ping");
  }
}

// ---------------- Wi-Fi ----------------

static void loadNetworks() {
  delete wifiMulti;
  wifiMulti = new WiFiMulti();
  knownCount = 0;
  SavedNet saved[MAX_SAVED];
  const uint8_t n = provLoad(saved, MAX_SAVED);
  for (uint8_t i = 0; i < n; i++, knownCount++) wifiMulti->addAP(saved[i].ssid, saved[i].pass);
#if HAS_SECRETS
  for (const auto &c : WIFI_NETWORKS)
    if (c.ssid && c.ssid[0] && strcmp(c.ssid, "your-ssid") != 0) {
      wifiMulti->addAP(c.ssid, c.pass);
      knownCount++;
    }
#endif
  Serial.printf("wifi: %u known networks\n", knownCount);
}

static void setSetup(const char *ap, const char *pass, const char *note) {
  xSemaphoreTake(lock, portMAX_DELAY);
  board.state = NET_SETUP;
  strlcpy(board.setupAp, ap, sizeof(board.setupAp));
  strlcpy(board.setupPass, pass, sizeof(board.setupPass));
  strlcpy(board.setupNote, note, sizeof(board.setupNote));
  lockedBump();
  xSemaphoreGive(lock);
}

static const uint32_t SETUP_TIMEOUT_MS = 5 * 60 * 1000;

static void runSetup(const char *why) {
  setupToggle = false;
  WiFi.disconnect();
  WiFi.mode(WIFI_AP_STA);
  uint8_t mac[6];
  WiFi.macAddress(mac);
  char ap[24], pass[12];
  snprintf(ap, sizeof(ap), "septena-%02X%02X", mac[4], mac[5]);
  snprintf(pass, sizeof(pass), "%08lu", (unsigned long)(esp_random() % 100000000UL));
  provStart(ap, pass);
  provSetNote(why);
  setSetup(ap, pass, why);
  Serial.printf("setup: hotspot %s open\n", ap);

  uint32_t until = millis() + SETUP_TIMEOUT_MS;
  for (;;) {
    SavedNet n;
    if (provLoop(&n)) {
      char msg[48];
      snprintf(msg, sizeof(msg), "Joining %s", n.ssid);
      setSetup(ap, pass, msg);
      WiFi.begin(n.ssid, n.pass);
      const uint32_t t0 = millis();
      while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) {
        SavedNet ignored;
        provLoop(&ignored);
        vTaskDelay(pdMS_TO_TICKS(20));
      }
      if (WiFi.status() == WL_CONNECTED) {
        provSave(n);
        Serial.printf("setup: joined %s, saved\n", n.ssid);
        break;
      }
      WiFi.disconnect();
      snprintf(msg, sizeof(msg), "Could not join %s", n.ssid);
      provSetNote("Could not join that network. Check the name and password.");
      setSetup(ap, pass, msg);
      until = millis() + SETUP_TIMEOUT_MS;
    }
    if (setupToggle) { setupToggle = false; break; }
    if (knownCount && (int32_t)(millis() - until) >= 0) break;
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  provStop();
  WiFi.mode(WIFI_STA);
  loadNetworks();
  setState(WiFi.status() == WL_CONNECTED ? NET_NO_TIME
                                         : (everConnected ? NET_OFFLINE : NET_CONNECTING));
}

static const uint32_t JOIN_GRACE_MS = 60 * 1000;

static bool timeValid() { return time(nullptr) > 1700000000; }

static void netTask(void *) {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("septena-orb");
  loadNetworks();
  configTzTime(TZ_POSIX_FALLBACK, "pool.ntp.org", "time.google.com");
  tls.setCACert(SEPTENA_ROOT_CA);
  uint32_t joinSince = millis();
  uint32_t nextFetch = 0;

  for (;;) {
    if (setupToggle || !knownCount) {
      runSetup(knownCount ? "" : "No Wi-Fi saved yet");
      joinSince = millis();
      continue;
    }
    if (WiFi.status() != WL_CONNECTED && liveUp) liveDown("wi-fi", 1000);
    static uint8_t wifiFails = 0;
    static bool wifiWasUp = false;
    if (WiFi.status() != WL_CONNECTED && wifiMulti->run(8000) != WL_CONNECTED) {
      setState(everConnected ? NET_OFFLINE : NET_CONNECTING);
      if (wifiWasUp) { Serial.println("wifi: lost connection"); wifiWasUp = false; }
      wifiFails++;
      Serial.printf("wifi: join failed (status %d, try %u)\n", (int)WiFi.status(), wifiFails);
      // A stuck STA after a drop can fail forever; reset the radio every 3 misses.
      if (wifiFails % 3 == 0) {
        Serial.println("wifi: resetting radio");
        WiFi.disconnect(true, false);
        WiFi.mode(WIFI_OFF);
        vTaskDelay(pdMS_TO_TICKS(500));
        WiFi.mode(WIFI_STA);
        WiFi.setHostname("septena-orb");
        loadNetworks();
      }
      if (!everConnected && millis() - joinSince > JOIN_GRACE_MS) {
        runSetup("Could not join a saved network");
        joinSince = millis();
        continue;
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!wifiWasUp) {
      wifiWasUp = true;
      wifiFails = 0;
      Serial.printf("wifi: %s %s rssi %d\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
      if (everConnected) refreshAsked = true;
    }
    if (!everConnected) everConnected = true;
    if (!timeValid()) {
      setState(NET_NO_TIME);
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!refreshToken.length()) {
      accessToken = "";
      pairStep();
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }

    sendPending();
    const uint32_t ms = millis();
    if (refreshAsked || (int32_t)(ms - nextFetch) >= 0) {
      refreshAsked = false;
      xSemaphoreTake(lock, portMAX_DELAY);
      board.fetching = true;
      lockedBump();
      xSemaphoreGive(lock);
      const bool ok = fetchSnapshot();
      xSemaphoreTake(lock, portMAX_DELAY);
      board.fetching = false;
      lockedBump();
      xSemaphoreGive(lock);
      nextFetch = millis() + (!ok ? FETCH_RETRY_MS : liveUp ? FETCH_LIVE_MS : FETCH_EVERY_MS);
    }
    if (board.fetchedMs) liveStep();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void netBegin() {
  lock = xSemaphoreCreateMutex();
  doneList = psTasks();
  prefs.begin("septena", true);
  refreshToken = prefs.getString("refresh", "");
  apiHost = prefs.getString("host", SEPTENA_HOST);
  if (!apiHost.length()) apiHost = SEPTENA_HOST;
  savedAccent565 = prefs.getUShort("accent", 0);
  prefs.end();
  if (savedAccent565) board.accent = savedAccent565;
  Serial.printf("auth: %s (host %s)\n", refreshToken.length() ? "have a session" : "not signed in", apiHost.c_str());
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}
