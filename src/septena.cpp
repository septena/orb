// Wi-Fi, the clock, sign-in and the Septena REST calls, on their own task so
// a slow network never stalls the face. See septena.h.
//
// The backend surface is the thin-client REST API the Apple Watch uses
// (septena backend/src/api/tasksRest.ts), behind the device sign-in by code
// (ADR 0016): the orb holds an ordinary app session, nothing more.
#include "septena.h"

#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiMulti.h>
#include <base64.h>
#include <esp_heap_caps.h>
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
static volatile bool setupToggle = false;
static bool refreshSoon = false;   // part of a refresh failed: try again soon
static bool everConnected = false;

// Tasks completed on this orb today. The server drops a completed task from
// Today, so the orb keeps its own copy to draw the ring as a day's progress.
static OrbTask *doneList = nullptr;   // MAX_TASKS, in PSRAM (netBegin)
static uint8_t doneCount = 0;
static char doneDay[11] = "";
// The day's slot order, by task id. See fetchToday.
static char slots[MAX_TASKS][16];
static uint8_t slotN = 0;

// Internal RAM is for TLS: the two connections leave about 34 KB. Task lists
// go to PSRAM.
static OrbTask *psTasks() {
  return (OrbTask *)heap_caps_calloc(MAX_TASKS, sizeof(OrbTask), MALLOC_CAP_SPIRAM);
}

// Verbs waiting to be sent.
enum Verb : uint8_t { V_COMPLETE = 0, V_ACCEPT, V_SEND_BACK, V_ANSWER };
struct PendingVerb {
  Verb verb;
  char id[16];
  char key[28];         // accept, send back: the hand-off the user saw
  uint16_t turnSeq;     // answer
  uint8_t option;       // answer
};
static PendingVerb pending[8];
static uint8_t pendingCount = 0;
static volatile bool extrasAsked = true;

// ---------------- Session ----------------
//
// The refresh token lives in NVS; the access token (1 h) only in RAM. The
// server rotates the refresh token on every use, so the new one is written
// before the access token is used.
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

static void saveRefresh(const String &t) {
  refreshToken = t;
  prefs.begin("septena", false);
  if (t.length()) prefs.putString("refresh", t);
  else prefs.remove("refresh");
  prefs.end();
}

bool netSnapshot(Snapshot *out, uint32_t have) {
  xSemaphoreTake(lock, portMAX_DELAY);
  const bool changed = board.seq != have;
  if (changed) *out = board;
  xSemaphoreGive(lock);
  return changed;
}

void netRefreshNow() { refreshAsked = true; extrasAsked = true; }
void netToggleSetup() { setupToggle = true; }

static void queueVerb(Verb verb, const char *id, const ReviewItem *r, uint8_t option) {
  if (pendingCount >= 8) return;
  PendingVerb &p = pending[pendingCount++];
  memset(&p, 0, sizeof(p));
  p.verb = verb;
  strlcpy(p.id, id, sizeof(p.id));
  if (r) { strlcpy(p.key, r->key, sizeof(p.key)); p.turnSeq = r->turnSeq; }
  p.option = option;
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
    if (doneCount < MAX_TASKS) doneList[doneCount++] = t;
    found = true;
    break;
  }
  // A Review task need not be on Today.
  ReviewItem *r = waiting(id);
  const bool accept = r && !r->question;
  if (accept) { setHandled(*r, HANDLED_ACCEPTED); found = true; }
  if (found) { queueVerb(accept ? V_ACCEPT : V_COMPLETE, id, accept ? r : nullptr, 0); lockedBump(); }
  xSemaphoreGive(lock);
}

void netSendBack(const char *id) {
  xSemaphoreTake(lock, portMAX_DELAY);
  ReviewItem *r = waiting(id);
  if (r && !r->question) {
    setHandled(*r, HANDLED_SENT_BACK);
    queueVerb(V_SEND_BACK, id, r, 0);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

void netAnswer(const char *id, uint8_t option) {
  xSemaphoreTake(lock, portMAX_DELAY);
  ReviewItem *r = waiting(id);
  if (r && r->question && option < r->optionN) {
    setHandled(*r, HANDLED_ANSWERED);
    queueVerb(V_ANSWER, id, r, option);
    lockedBump();
  }
  xSemaphoreGive(lock);
}

// ---------------- HTTP ----------------

// The whole body goes to PSRAM first and is parsed from there. Parsing straight
// from the TLS stream cut responses short (IncompleteInput, seen on Today and
// Completed), and one cut response left the ring without its done tasks.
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

// One request on a kept-alive connection, so a refresh pays for one TLS
// handshake and not four. Returns the HTTP status, or a negative number when
// the request never got an answer (-1) or the answer was cut (-2).
static int apiOnce(const char *method, const String &path, const String &body, bool auth,
                   JsonDocument *out, JsonDocument *filter) {
  static HTTPClient http;
  http.setReuse(true);
  http.setTimeout(15000);
  if (!http.begin(tls, SEPTENA_HOST, 443, path, true)) return -1;
  http.addHeader("X-Septena-Client", SEPTENA_CLIENT);
  http.addHeader("X-Septena-TimeZone", TZ_IANA);
  if (body.length()) http.addHeader("Content-Type", "application/json");
  if (auth) http.addHeader("Authorization", "Bearer " + accessToken);
  int code = http.sendRequest(method, (uint8_t *)body.c_str(), body.length());
  if (code > 0) {
    BodyBuffer buf;
    const int expect = http.getSize();
    const int got = http.writeToStream(&buf);   // always: the next request needs it drained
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
  http.end();
  return code;
}

static int api(const char *method, const String &path, const String &body, bool auth,
               JsonDocument *out, JsonDocument *filter = nullptr) {
  int code = apiOnce(method, path, body, auth, out, filter);
  // The server may have closed an idle kept-alive connection, or the answer
  // was cut. Once more on a new one. A refresh rotates its token, so it is
  // repeated only when it never reached an answer.
  const bool rotates = path == "/v1/auth/refresh";
  if (code < 0 && !(rotates && code == -2)) {
    Serial.printf("http %s %s: %d, again\n", method, path.c_str(), code);
    tls.stop();
    if (out) out->clear();
    code = apiOnce(method, path, body, auth, out, filter);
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
    // Revoked in Septena (Settings, devices) or expired: sign in again.
    Serial.printf("auth: refresh refused (%d), signing out\n", code);
    saveRefresh("");
    accessToken = "";
    return ACCESS_SIGNED_OUT;
  }
  return ACCESS_NET;
}

// A call with the access token. On 401 it refreshes once and tries again.
static int authed(const char *method, const String &path, const String &body,
                  JsonDocument *out, JsonDocument *filter = nullptr) {
  Access a = ensureAccess();
  if (a == ACCESS_SIGNED_OUT) return 401;
  if (a == ACCESS_NET) return -1;
  int code = api(method, path, body, true, out, filter);
  if (code == 401) {
    accessToken = "";
    a = ensureAccess();
    if (a == ACCESS_SIGNED_OUT) return 401;
    if (a == ACCESS_NET) return -1;
    if (out) out->clear();
    code = api(method, path, body, true, out, filter);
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
    Serial.printf("pair: code %s\n", pairCode);
    xSemaphoreTake(lock, portMAX_DELAY);
    strlcpy(board.pairCode, pairCode, sizeof(board.pairCode));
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
    refreshAsked = true;
  }
}

// ---------------- Today ----------------

static void fillTask(OrbTask &t, JsonObject o) {
  memset(&t, 0, sizeof(t));
  strlcpy(t.id, o["id"] | "", sizeof(t.id));
  strlcpy(t.title, o["title"] | "", sizeof(t.title));
  strlcpy(t.area, o["area"] | "", sizeof(t.area));
  strlcpy(t.deadline, o["deadline"] | "", sizeof(t.deadline));
  t.days = o["daysOnToday"] | 0;
  t.starred = o["starred"] | false;
  t.inbox = (o["inbox"] | false) || !t.area[0];
}

// An advent calendar: every task keeps its slot for the whole day, and a
// finished task fills its slot instead of leaving the ring. The slots are the
// app's order as first seen today; a task that arrives later goes in after
// its neighbour in that order. Finished tasks the orb has never seen (it
// restarted) take the first slots. `slots` holds the ids between calls.
static uint8_t mergeSlots(char (*slots)[16], uint8_t &slotCount, uint8_t max,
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
    for (uint8_t k = 0; k < slotCount; k++) if (strcmp(slots[k], done[i].id) == 0) slotted = true;
    if (!slotted) { out[n] = done[i]; out[n].done = true; n++; }
  }
  for (uint8_t k = 0; k < slotCount && n < max; k++) {
    const int16_t d = findDone(slots[k]);
    if (d >= 0) {
      if (!inOut(slots[k])) { out[n] = done[d]; out[n].done = true; n++; }
      continue;
    }
    const int16_t o = findOpen(slots[k]);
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
  for (uint8_t i = 0; i < n; i++) strlcpy(slots[i], out[i].id, 16);
  return n;
}

static void fillDone(OrbTask &t, JsonObject o) {
  fillTask(t, o);
  t.done = true;
}

// ---------------- Arrivals ----------------
//
// The first good read after a start is the baseline and announces nothing.
// A failed read changes nothing. See docs/ROADMAP.md.

// A request is new when its key was not on the last good read: the task with
// reviewAt, or the task with the question's turn. `list` is questions first.
static const uint8_t MAX_KEYS = 60;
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

// The added view lists what was created in the last 24 hours, by the user on
// another device or by an agent. Ids already announced are remembered, so a
// task that leaves the view and comes back (completed, reopened) is not new.
static void fetchAdded() {
  static const uint8_t MAX_SEEN = 200;
  static char (*seen)[16] = nullptr;
  static uint8_t seenN = 0, seenAt = 0;
  static bool baseline = false;
  if (!seen) seen = (char (*)[16])heap_caps_calloc(MAX_SEEN, 16, MALLOC_CAP_SPIRAM);
  if (!seen) return;

  JsonDocument filter;
  JsonObject f = filter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "addedBy", "agentName"}) f[k] = true;
  JsonDocument d(&psram);
  const int code = authed("GET", "/v1/tasks?view=added", "", &d, &filter);
  if (code != 200) return;   // also a backend that has no such view yet

  uint8_t fresh = 0;
  bool oneAgent = true;
  char title[112] = "", who[28] = "";
  for (JsonObject o : d["tasks"].as<JsonArray>()) {
    const char *id = o["id"] | "";
    bool known = false;
    for (uint8_t i = 0; i < seenN; i++) if (strcmp(seen[i], id) == 0) { known = true; break; }
    if (known) continue;
    strlcpy(seen[seenAt], id, 16);   // overwrites the oldest when full
    seenAt = (seenAt + 1) % MAX_SEEN;
    if (seenN < MAX_SEEN) seenN++;
    if (!baseline) continue;
    const bool agent = strcmp(o["addedBy"] | "", "agent") == 0;
    const char *name = agent ? (o["agentName"] | "Claude") : "";
    if (!fresh) {
      strlcpy(title, o["title"] | "", sizeof(title));
      strlcpy(who, name, sizeof(who));
    } else if (strncmp(who, name, sizeof(who) - 1) != 0) oneAgent = false;
    fresh++;
  }
  baseline = true;
  if (!fresh) return;
  xSemaphoreTake(lock, portMAX_DELAY);
  board.addedNew.seq++;
  board.addedNew.n = fresh;
  strlcpy(board.addedNew.title, title, sizeof(board.addedNew.title));
  strlcpy(board.addedNew.who, oneAgent ? who : "", sizeof(board.addedNew.who));
  lockedBump();
  xSemaphoreGive(lock);
  Serial.printf("arrived: %u added by %s\n", fresh, who[0] ? who : "you");
}

static bool fetchToday() {
  JsonDocument filter;
  filter["today"] = true;
  filter["total"] = true;
  filter["accent"]["id"] = true;
  filter["accent"]["dark"] = true;
  JsonObject f = filter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "area", "inbox", "daysOnToday", "deadline", "starred"}) f[k] = true;

  JsonDocument today(&psram);
  int code = authed("GET", "/v1/tasks?view=today&limit=" + String(MAX_TASKS), "", &today, &filter);
  if (code == 401) { setState(NET_PAIRING); return false; }
  if (code != 200) { setError("Could not load Today"); return false; }
  const char *day = today["today"] | "";

  JsonDocument rfilter;
  JsonObject rf = rfilter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "area", "inbox", "deadline", "starred", "reviewNote", "reviewAt"}) rf[k] = true;
  JsonDocument review(&psram);
  code = authed("GET", "/v1/tasks?view=review&limit=50", "", &review, &rfilter);
  const bool reviewOk = code == 200;

  JsonDocument qfilter;
  JsonObject qf = qfilter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "area", "inbox", "deadline", "starred", "question", "options", "turnSeq"}) qf[k] = true;
  JsonDocument questions(&psram);
  code = authed("GET", "/v1/tasks?view=questions&limit=50", "", &questions, &qfilter);
  // 400: a backend without the view. Then there are no questions to show.
  const bool questionsOk = code == 200 || code == 400;
  const bool waitOk = reviewOk && questionsOk;

  // Done today, from the server: the completed view is newest first, so stop
  // at the first task completed before today. completedAt is local time in
  // the user's zone, so its date part compares with `today`.
  JsonDocument cfilter;
  JsonObject cf = cfilter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "area", "inbox", "completedAt", "starred"}) cf[k] = true;
  JsonDocument completed(&psram);
  code = authed("GET", "/v1/tasks?view=completed&limit=" + String(MAX_TASKS), "", &completed, &cfilter);
  const bool completedOk = code == 200;
  // A failed read keeps the last good list: an empty one would blank the
  // filled slots until the next fetch (seen: a truncated response).
  static OrbTask *serverDone = psTasks();
  static uint8_t serverDoneN = 0;
  static char serverDoneDay[11] = "";
  if (completedOk) {
    strlcpy(serverDoneDay, day, sizeof(serverDoneDay));
    serverDoneN = 0;
    for (JsonObject o : completed["tasks"].as<JsonArray>()) {
      const char *at = o["completedAt"] | "";
      if (strncmp(at, day, 10) != 0) break;
      if (serverDoneN >= MAX_TASKS) break;
      fillDone(serverDone[serverDoneN++], o);
    }
  }

  static OrbTask *fresh = psTasks();
  uint8_t n = 0;
  if (strcmp(day, doneDay) != 0) {
    xSemaphoreTake(lock, portMAX_DELAY);
    doneCount = 0;
    slotN = 0;
    xSemaphoreGive(lock);
    strlcpy(doneDay, day, sizeof(doneDay));
  }

  static OrbTask *open = psTasks();
  uint8_t openN = 0;
  for (JsonObject o : today["tasks"].as<JsonArray>()) {
    if (openN >= MAX_TASKS) break;
    fillTask(open[openN], o);
    if (waitOk) {
      for (JsonObject r : review["tasks"].as<JsonArray>())
        if (strcmp(r["id"] | "", open[openN].id) == 0) { open[openN].review = true; break; }
      for (JsonObject r : questions["tasks"].as<JsonArray>())
        if (strcmp(r["id"] | "", open[openN].id) == 0) { open[openN].review = true; break; }
    }
    openN++;
  }

  xSemaphoreTake(lock, portMAX_DELAY);
  // Done = the server's list plus completions from this orb still in flight.
  static OrbTask *done = psTasks();
  uint8_t doneN = 0;
  for (uint8_t i = 0; i < serverDoneN; i++) done[doneN++] = serverDone[i];
  for (uint8_t i = 0; i < doneCount && doneN < MAX_TASKS; i++) {
    bool known = false;
    for (uint8_t k = 0; k < serverDoneN; k++) if (strcmp(serverDone[k].id, doneList[i].id) == 0) known = true;
    if (!known) { done[doneN] = doneList[i]; done[doneN].done = true; doneN++; }
  }

  n = mergeSlots(slots, slotN, MAX_TASKS, done, doneN, open, openN, fresh);

  memcpy(board.tasks, fresh, sizeof(OrbTask) * n);
  board.count = n;
  board.openTotal = today["total"] | openN;
  board.doneKnown = strcmp(serverDoneDay, day) == 0;
  if (waitOk) {
    // Keep what was handled here and is still in flight, so it stays filled.
    static ReviewItem *was = (ReviewItem *)heap_caps_calloc(MAX_REVIEW, sizeof(ReviewItem), MALLOC_CAP_SPIRAM);
    static WaitKey *keys = (WaitKey *)heap_caps_calloc(MAX_KEYS, sizeof(WaitKey), MALLOC_CAP_SPIRAM);
    const uint8_t wasN = board.reviewN;
    memcpy(was, board.review, sizeof(ReviewItem) * wasN);
    uint8_t keyN = 0;
    board.reviewN = 0;
    board.reviewCount = 0;
    board.questionCount = 0;
    auto take = [&](JsonObject o, bool question) {
      const char *id = o["id"] | "";
      // A task that waits for both is one row: the question wins.
      if (!question)
        for (uint8_t k = 0; k < keyN; k++) if (keys[k].question && strcmp(keys[k].id, id) == 0) return;
      if (question) board.questionCount++;
      else board.reviewCount++;
      if (keyN < MAX_KEYS) {
        WaitKey &w = keys[keyN++];
        strlcpy(w.id, id, sizeof(w.id));
        w.question = question;
        if (question) snprintf(w.key, sizeof(w.key), "q%s:%u", id, o["turnSeq"] | 0);
        else snprintf(w.key, sizeof(w.key), "r%s:%s", id, o["reviewAt"] | "");
      }
      if (board.reviewN >= MAX_REVIEW) return;
      ReviewItem &ri = board.review[board.reviewN++];
      memset(&ri, 0, sizeof(ri));
      fillTask(ri.t, o);
      ri.t.review = true;
      ri.question = question;
      strlcpy(ri.note, (question ? o["question"] : o["reviewNote"]) | "", sizeof(ri.note));
      strlcpy(ri.key, o["reviewAt"] | "", sizeof(ri.key));
      ri.turnSeq = o["turnSeq"] | 0;
      if (question)
        for (JsonVariant v : o["options"].as<JsonArray>()) {
          if (ri.optionN >= MAX_OPTIONS) { ri.moreOptions = true; break; }
          strlcpy(ri.options[ri.optionN++], v | "", sizeof(ri.options[0]));
        }
      for (uint8_t k = 0; k < wasN; k++)
        if (strcmp(was[k].t.id, id) == 0 && was[k].question == question && was[k].turnSeq == ri.turnSeq &&
            strcmp(was[k].key, ri.key) == 0) setHandled(ri, was[k].handled);
    };
    for (JsonObject o : questions["tasks"].as<JsonArray>()) take(o, true);
    for (JsonObject o : review["tasks"].as<JsonArray>()) take(o, false);
    noteWaiting(keys, keyN);
  }
  const char *accent = today["accent"]["dark"] | "";
  // Colorful is several colors, not blue. Its key color is the brand's, as on
  // the app's Magic Plus; a fruit the user picked is an override.
  if (strcmp(today["accent"]["id"] | "", "colorful") == 0) accent = BRAND_ACCENT;
  if (strlen(accent) == 7 && accent[0] == '#') {
    const uint32_t v = strtoul(accent + 1, nullptr, 16);
    const uint8_t r = (v >> 16) & 0xFF, g = (v >> 8) & 0xFF, b = v & 0xFF;
    board.accent = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
  }
  strlcpy(board.today, day, sizeof(board.today));
  board.fetchedMs = millis();
  board.state = NET_READY;
  lockedBump();
  xSemaphoreGive(lock);
  if (!completedOk) refreshSoon = true;
  Serial.printf("today %s: %u open, %u done (%u from server), %u in review, %u questions, accent %s\n", day,
                openN, doneN, serverDoneN, board.reviewCount, board.questionCount, accent[0] ? accent : "none");
  return true;
}

// Sends one waiting verb. A refusal puts the task back.
static void sendPending() {
  PendingVerb p;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!pendingCount) { xSemaphoreGive(lock); return; }
  p = pending[0];
  xSemaphoreGive(lock);

  static const char *const PATHS[] = {"/complete", "/accept", "/send_back", "/answer"};
  JsonDocument req;
  req.to<JsonObject>();
  String body;
  if ((p.verb == V_ACCEPT || p.verb == V_SEND_BACK) && p.key[0]) req["reviewAt"] = (const char *)p.key;
  if (p.verb == V_ANSWER) { req["option"] = p.option; req["inReplyTo"] = p.turnSeq; }
  if (p.verb != V_COMPLETE) serializeJson(req, body);
  const int code = authed("POST", String("/v1/tasks/") + p.id + PATHS[p.verb], body, nullptr);
  const bool ok = code >= 200 && code < 300;
  if (!ok && code < 0) { vTaskDelay(pdMS_TO_TICKS(2000)); return; }   // no answer: keep it queued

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
    for (uint8_t i = 0; i < board.reviewN; i++)
      if (strcmp(board.review[i].t.id, p.id) == 0) setHandled(board.review[i], HANDLED_NO);
    lockedBump();
  }
  xSemaphoreGive(lock);
  Serial.printf("%s %s: %d\n", PATHS[p.verb] + 1, p.id, code);
  if (!ok)
    setError(code == 401   ? "Signed out of Septena"
             : code == 422 && p.verb != V_COMPLETE ? "Already handled elsewhere"
                           : "Could not save. Try again.");
  refreshAsked = true;
}

// ---------------- Week ahead ----------------

// "2026-11-24" + k days, through mktime at noon (no DST edge).
static void addDays(const char *ymd, int k, char *out) {
  int y = 0, m = 0, d = 0;
  sscanf(ymd, "%d-%d-%d", &y, &m, &d);
  struct tm t = {};
  t.tm_year = y - 1900;
  t.tm_mon = m - 1;
  t.tm_mday = d + k;
  t.tm_hour = 12;
  t.tm_isdst = -1;
  mktime(&t);
  strftime(out, 11, "%Y-%m-%d", &t);
}

static bool fetchExtras() {
  char day[11];
  xSemaphoreTake(lock, portMAX_DELAY);
  strlcpy(day, board.today, sizeof(day));
  xSemaphoreGive(lock);
  if (!day[0]) return false;

  JsonDocument ufilter;
  JsonObject uf = ufilter["tasks"].add<JsonObject>();
  for (const char *k : {"title", "scheduled", "deadline"}) uf[k] = true;
  JsonDocument up(&psram);
  const int ucode = authed("GET", "/v1/tasks?view=upcoming&limit=200", "", &up, &ufilter);


  static WeekDay week[7];
  if (ucode == 200) {
    memset(week, 0, sizeof(week));
    for (uint8_t k = 0; k < 7; k++) addDays(day, k + 1, week[k].date);
    for (JsonObject o : up["tasks"].as<JsonArray>()) {
      const char *sch = o["scheduled"] | "";
      const char *dl = o["deadline"] | "";
      for (uint8_t k = 0; k < 7; k++) {
        WeekDay &w = week[k];
        if (strncmp(sch, w.date, 10) == 0) {
          w.count++;
          if (w.titleN < 3) strlcpy(w.titles[w.titleN++], o["title"] | "", sizeof(w.titles[0]));
        }
        if (strncmp(dl, w.date, 10) == 0) w.due = true;
      }
    }
  }
  // Deadlines in the week on tasks that sit on Today count too.
  xSemaphoreTake(lock, portMAX_DELAY);
  if (ucode == 200) {
    for (uint8_t i = 0; i < board.count; i++)
      for (uint8_t k = 0; k < 7; k++)
        if (board.tasks[i].deadline[0] && strcmp(board.tasks[i].deadline, week[k].date) == 0) week[k].due = true;
    memcpy(board.week, week, sizeof(week));
    board.weekValid = true;
  }
  lockedBump();
  xSemaphoreGive(lock);
  Serial.printf("week: %s\n", ucode == 200 ? "ok" : "failed");
  return ucode == 200;
}

// ---------------- Live ----------------
//
// GET /v1/tasks/live (septena docs/COMPANION_DEVICES_SPEC.md section 4): a
// WebSocket that sends {"rev":n} on every change to the account. It carries no
// data; the orb refetches. Without it the orb polls. A client this small does
// not need a library: text frames in, masked text and pongs out.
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

// Exactly n bytes, or false after two seconds.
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
  if (!liveTls.connect(SEPTENA_HOST, 443, 8000)) { liveFail("connect"); return; }
  uint8_t key[16];
  esp_fill_random(key, sizeof(key));
  String req = "GET /v1/tasks/live HTTP/1.1\r\nHost: " SEPTENA_HOST
               "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n"
               "X-Septena-Client: " SEPTENA_CLIENT "\r\nSec-WebSocket-Key: ";
  req += base64::encode(key, sizeof(key)) + "\r\nAuthorization: Bearer " + accessToken + "\r\n\r\n";
  if (liveTls.write((const uint8_t *)req.c_str(), req.length()) != req.length()) { liveFail("write"); return; }
  // The response head, byte by byte up to the blank line.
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
  const int code = atoi(head + 9);   // "HTTP/1.1 101"
  if (code != 101) {
    Serial.printf("live: refused %d\n", code);
    if (code == 401) accessToken = "";
    // Not deployed, or not in the plan: polling does the work.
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
    if (!r) continue;                // "pong"
    const long rev = atol(r + 6);
    if (rev == lastRev) continue;
    lastRev = rev;
    refreshAsked = true;
    extrasAsked = true;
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

// The device opens a hotspot "septena-XXXX" with a random 8-digit password,
// both on the screen; a phone that joins it gets the setup page. Copied from
// tinytram (a1471c4). It ends when the device joins a network, when BOOT is
// held again, or after the timeout when it already knows networks.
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
  configTzTime(TZ_POSIX, "pool.ntp.org", "time.google.com");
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
    if (WiFi.status() != WL_CONNECTED && wifiMulti->run(8000) != WL_CONNECTED) {
      setState(everConnected ? NET_OFFLINE : NET_CONNECTING);
      if (!everConnected && millis() - joinSince > JOIN_GRACE_MS) {
        runSetup("Could not join a saved network");
        joinSince = millis();
        continue;
      }
      vTaskDelay(pdMS_TO_TICKS(2000));
      continue;
    }
    if (!everConnected) {
      everConnected = true;
      Serial.printf("wifi: %s %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
    }
    // TLS checks certificate dates, so nothing talks to Septena before NTP.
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
      const bool ok = fetchToday();
      if (ok) fetchAdded();
      xSemaphoreTake(lock, portMAX_DELAY);
      board.fetching = false;
      lockedBump();
      xSemaphoreGive(lock);
      nextFetch = millis() + (!ok || refreshSoon ? FETCH_RETRY_MS : liveUp ? FETCH_LIVE_MS : FETCH_EVERY_MS);
      refreshSoon = false;
    }
    static uint32_t nextExtras = 0;
    if (board.fetchedMs && (extrasAsked || (int32_t)(millis() - nextExtras) >= 0)) {
      extrasAsked = false;
      const bool ok = fetchExtras();
      nextExtras = millis() + (ok ? EXTRAS_EVERY_MS : FETCH_RETRY_MS);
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
  prefs.end();
  Serial.printf("auth: %s\n", refreshToken.length() ? "have a session" : "not signed in");
  // TLS needs a deep stack. Core 0, next to the Wi-Fi stack; the face runs
  // on the Arduino loop (core 1).
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}
