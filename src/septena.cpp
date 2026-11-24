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
static bool everConnected = false;

// Tasks completed on this orb today. The server drops a completed task from
// Today, so the orb keeps its own copy to draw the ring as a day's progress.
static OrbTask doneList[MAX_TASKS];
static uint8_t doneCount = 0;
static char doneDay[11] = "";
// The day's slot order, by task id. See fetchToday.
static char slots[MAX_TASKS][16];
static uint8_t slotN = 0;

// Verbs waiting to be sent.
enum Verb : uint8_t { VERB_COMPLETE = 0, VERB_TODAY };
struct Pending {
  char id[16];
  Verb verb;
};
static Pending pending[8];
static uint8_t pendingCount = 0;

// Inbox tasks moved to Today on this orb today; they stay in the Inbox ring
// as filled slots, the same advent-calendar rule as Today.
static OrbTask movedList[MAX_INBOX];
static uint8_t movedCount = 0;
static char inboxSlots[MAX_INBOX][16];
static uint8_t inboxSlotN = 0;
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

static void queueVerb(const char *id, Verb v) {
  if (pendingCount >= 8) return;
  strlcpy(pending[pendingCount].id, id, 16);
  pending[pendingCount].verb = v;
  pendingCount++;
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
  for (uint8_t i = 0; i < board.reviewN; i++) {
    OrbTask &t = board.review[i].t;
    if (strcmp(t.id, id) != 0 || t.done) continue;
    t.done = true;
    found = true;
  }
  if (found) { queueVerb(id, VERB_COMPLETE); lockedBump(); }
  xSemaphoreGive(lock);
}

void netMoveToToday(const char *id) {
  xSemaphoreTake(lock, portMAX_DELAY);
  for (uint8_t i = 0; i < board.inboxN; i++) {
    OrbTask &t = board.inbox[i];
    if (strcmp(t.id, id) != 0 || t.done) continue;
    t.done = true;
    if (movedCount < MAX_INBOX) movedList[movedCount++] = t;
    queueVerb(id, VERB_TODAY);
    lockedBump();
    break;
  }
  xSemaphoreGive(lock);
}

// ---------------- HTTP ----------------

// One request. Returns the HTTP status, or a negative number when the request
// never got an answer (-1) or the answer did not parse (-2).
static int api(const char *method, const String &path, const String &body, bool auth,
               JsonDocument *out, JsonDocument *filter = nullptr) {
  HTTPClient http;
  http.useHTTP10(true);   // no chunked encoding, so the body can be parsed as a stream
  http.setTimeout(15000);
  if (!http.begin(tls, SEPTENA_HOST, 443, path, true)) return -1;
  http.addHeader("X-Septena-Client", SEPTENA_CLIENT);
  http.addHeader("X-Septena-TimeZone", TZ_IANA);
  if (body.length()) http.addHeader("Content-Type", "application/json");
  if (auth) http.addHeader("Authorization", "Bearer " + accessToken);
  int code = http.sendRequest(method, (uint8_t *)body.c_str(), body.length());
  if (code > 0 && out) {
    DeserializationError e = filter
        ? deserializeJson(*out, http.getStream(), DeserializationOption::Filter(*filter))
        : deserializeJson(*out, http.getStream());
    if (e && code >= 200 && code < 300) {
      Serial.printf("json: %s\n", e.c_str());
      code = -2;
    }
  }
  if (code < 0) Serial.printf("http %s %s: %d\n", method, path.c_str(), code);
  http.end();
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

static bool fetchToday() {
  JsonDocument filter;
  filter["today"] = true;
  filter["total"] = true;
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
  for (const char *k : {"id", "title", "area", "inbox", "deadline", "starred", "reviewNote"}) rf[k] = true;
  JsonDocument review(&psram);
  code = authed("GET", "/v1/tasks?view=review&limit=50", "", &review, &rfilter);
  const bool reviewOk = code == 200;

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
  static OrbTask serverDone[MAX_TASKS];
  static uint8_t serverDoneN = 0;
  if (completedOk) {
    serverDoneN = 0;
    for (JsonObject o : completed["tasks"].as<JsonArray>()) {
      const char *at = o["completedAt"] | "";
      if (strncmp(at, day, 10) != 0) break;
      if (serverDoneN >= MAX_TASKS) break;
      fillDone(serverDone[serverDoneN++], o);
    }
  }

  static OrbTask fresh[MAX_TASKS];
  uint8_t n = 0;
  if (strcmp(day, doneDay) != 0) {
    xSemaphoreTake(lock, portMAX_DELAY);
    doneCount = 0;
    slotN = 0;
    movedCount = 0;
    inboxSlotN = 0;
    xSemaphoreGive(lock);
    strlcpy(doneDay, day, sizeof(doneDay));
  }

  static OrbTask open[MAX_TASKS];
  uint8_t openN = 0;
  for (JsonObject o : today["tasks"].as<JsonArray>()) {
    if (openN >= MAX_TASKS) break;
    fillTask(open[openN], o);
    if (reviewOk) {
      for (JsonObject r : review["tasks"].as<JsonArray>()) {
        if (strcmp(r["id"] | "", open[openN].id) == 0) { open[openN].review = true; break; }
      }
    }
    openN++;
  }

  xSemaphoreTake(lock, portMAX_DELAY);
  // Done = the server's list plus completions from this orb still in flight.
  static OrbTask done[MAX_TASKS];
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
  board.reviewCount = reviewOk ? review["tasks"].as<JsonArray>().size() : board.reviewCount;
  if (reviewOk) {
    // Keep accepts still in flight marked, so the slot stays filled.
    char accepted[MAX_REVIEW][16];
    uint8_t acceptedN = 0;
    for (uint8_t i = 0; i < board.reviewN; i++)
      if (board.review[i].t.done && acceptedN < MAX_REVIEW) strlcpy(accepted[acceptedN++], board.review[i].t.id, 16);
    board.reviewN = 0;
    for (JsonObject r : review["tasks"].as<JsonArray>()) {
      if (board.reviewN >= MAX_REVIEW) break;
      ReviewItem &ri = board.review[board.reviewN++];
      fillTask(ri.t, r);
      ri.t.review = true;
      strlcpy(ri.note, r["reviewNote"] | "", sizeof(ri.note));
      for (uint8_t k = 0; k < acceptedN; k++) if (strcmp(accepted[k], ri.t.id) == 0) ri.t.done = true;
    }
  }
  const char *accent = today["accent"]["dark"] | "";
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
  Serial.printf("today %s: %u open, %u done (%u from server), %u in review, accent %s\n", day,
                openN, doneN, serverDoneN, board.reviewCount, accent[0] ? accent : "none");
  return true;
}

// Sends one waiting verb. A refusal puts the task back.
static void sendPending() {
  Pending p;
  xSemaphoreTake(lock, portMAX_DELAY);
  if (!pendingCount) { xSemaphoreGive(lock); return; }
  p = pending[0];
  xSemaphoreGive(lock);

  const char *path = p.verb == VERB_TODAY ? "/today" : "/complete";
  const int code = authed("POST", String("/v1/tasks/") + p.id + path, "", nullptr);
  const bool ok = code >= 200 && code < 300;
  if (!ok && code < 0) { vTaskDelay(pdMS_TO_TICKS(2000)); return; }   // no answer: keep it queued

  xSemaphoreTake(lock, portMAX_DELAY);
  memmove(&pending[0], &pending[1], sizeof(Pending) * (pendingCount - 1));
  pendingCount--;
  if (!ok) {
    OrbTask *list = p.verb == VERB_TODAY ? movedList : doneList;
    uint8_t &count = p.verb == VERB_TODAY ? movedCount : doneCount;
    for (uint8_t i = 0; i < count; i++) {
      if (strcmp(list[i].id, p.id) != 0) continue;
      memmove(&list[i], &list[i + 1], sizeof(OrbTask) * (count - i - 1));
      count--;
      break;
    }
    for (uint8_t i = 0; i < board.count; i++)
      if (strcmp(board.tasks[i].id, p.id) == 0) board.tasks[i].done = false;
    for (uint8_t i = 0; i < board.reviewN; i++)
      if (strcmp(board.review[i].t.id, p.id) == 0) board.review[i].t.done = false;
    for (uint8_t i = 0; i < board.inboxN; i++)
      if (strcmp(board.inbox[i].id, p.id) == 0) board.inbox[i].done = false;
    lockedBump();
  }
  xSemaphoreGive(lock);
  Serial.printf("%s %s: %d\n", p.verb == VERB_TODAY ? "today" : "complete", p.id, code);
  if (!ok) setError(code == 401 ? "Signed out of Septena" : "Could not save. Try again.");
  refreshAsked = true;
  extrasAsked = true;
}

// ---------------- Week ahead and Inbox ----------------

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

  JsonDocument ifilter;
  ifilter["total"] = true;
  JsonObject inf = ifilter["tasks"].add<JsonObject>();
  for (const char *k : {"id", "title", "area", "inbox", "deadline", "starred"}) inf[k] = true;
  JsonDocument inbox(&psram);
  const int icode = authed("GET", "/v1/tasks?view=inbox&limit=" + String(MAX_INBOX), "", &inbox, &ifilter);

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
  if (icode == 200) {
    static OrbTask open[MAX_INBOX], merged[MAX_INBOX];
    uint8_t openN = 0;
    for (JsonObject o : inbox["tasks"].as<JsonArray>()) {
      if (openN >= MAX_INBOX) break;
      fillTask(open[openN++], o);
    }
    board.inboxN = mergeSlots(inboxSlots, inboxSlotN, MAX_INBOX, movedList, movedCount, open, openN, merged);
    memcpy(board.inbox, merged, sizeof(OrbTask) * board.inboxN);
    board.inboxTotal = inbox["total"] | openN;
  }
  lockedBump();
  xSemaphoreGive(lock);
  Serial.printf("extras: week %s, inbox %u (%d)\n", ucode == 200 ? "ok" : "failed", board.inboxN, icode);
  return ucode == 200 && icode == 200;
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
      xSemaphoreTake(lock, portMAX_DELAY);
      board.fetching = false;
      lockedBump();
      xSemaphoreGive(lock);
      nextFetch = millis() + (ok ? FETCH_EVERY_MS : FETCH_RETRY_MS);
    }
    static uint32_t nextExtras = 0;
    if (board.fetchedMs && (extrasAsked || (int32_t)(millis() - nextExtras) >= 0)) {
      extrasAsked = false;
      const bool ok = fetchExtras();
      nextExtras = millis() + (ok ? EXTRAS_EVERY_MS : FETCH_RETRY_MS);
    }
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

void netBegin() {
  lock = xSemaphoreCreateMutex();
  prefs.begin("septena", true);
  refreshToken = prefs.getString("refresh", "");
  prefs.end();
  Serial.printf("auth: %s\n", refreshToken.length() ? "have a session" : "not signed in");
  // TLS needs a deep stack. Core 0, next to the Wi-Fi stack; the face runs
  // on the Arduino loop (core 1).
  xTaskCreatePinnedToCore(netTask, "net", 16384, nullptr, 1, nullptr, 0);
}
