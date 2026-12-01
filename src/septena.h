// The orb's view of one Septena account over the open Companion Snapshot API
// (GET /v1/companion/snapshot, septena CD5 #979), live revision socket
// (/v1/tasks/live), and companion verbs. All network work runs on its own task
// (septena.cpp); the face reads a copy under a mutex.
#pragma once

#include <Arduino.h>
#include <time.h>

enum NetState : uint8_t {
  NET_CONNECTING = 0,   // joining Wi-Fi
  NET_SETUP,            // the Wi-Fi hotspot is open
  NET_NO_TIME,          // on Wi-Fi, waiting for the clock (TLS needs it)
  NET_PAIRING,          // showing a sign-in code
  NET_READY,            // signed in; snapshot is valid once fetchedMs != 0
  NET_OFFLINE,          // was online, lost Wi-Fi
};

enum DueState : uint8_t {
  DUE_NONE = 0,
  DUE_SOON,
  DUE_TODAY,
  DUE_PAST,
};

static const uint8_t MAX_TASKS = 36;

struct OrbTask {
  char id[16];
  char title[112];
  char area[40];        // display name, empty for Inbox
  char areaEmoji[20];   // UTF-8 emoji from the task's parent area (or project's area)
  char deadline[11];    // YYYY-MM-DD or empty
  char waitingOn[40];   // person name when delegated (REVIEW_SPEC §6)
  uint16_t days;        // days carried over on Today
  DueState dueState;    // server-decided deadline state
  bool inbox;
  bool proposal;
  bool starred;
  bool stuck;           // server-decided aging/deferral state
  bool working;         // an agent currently holds a live claim
  bool workedOnToday;   // open task with a stopped Do session today
  bool review;          // waits in Review (an agent finished it or asked)
  bool done;            // completed today (server, or this orb in flight)
};

// Active Do session synced across every device (DO_SPEC §7).
struct DoingState {
  bool active = false;
  char sessionId[40] = "";
  char taskId[16] = "";
  char title[112] = "";
  int64_t startedEpoch = 0;   // UTC epoch seconds
  uint16_t plannedMinutes = 0; // 0 = counting up
  int32_t clockSkewSec = 0;    // server now - local clock at fetch
};

// Something an agent waits for: a hand-off to review, or an open question.
// Questions come first, newest first within each kind.
static const uint8_t MAX_REVIEW = 8;
static const uint8_t MAX_OPTIONS = 4;
enum Handled : uint8_t { HANDLED_NO = 0, HANDLED_ACCEPTED, HANDLED_SENT_BACK, HANDLED_ANSWERED };
struct ReviewItem {
  OrbTask t;                    // t.done: handled on this orb
  char note[240];               // what to check, or the question
  char key[28];                 // reviewAt; names this hand-off
  char eventKey[48];            // server-supplied dedupe key
  bool question;
  uint16_t turnSeq;             // question only; names this question
  uint8_t optionN;              // question only: how many are kept here
  bool moreOptions;             // it has more than the orb can show
  char options[MAX_OPTIONS][64];
  Handled handled;
};

// Something that arrived since the last good read, for the face to show once.
// `seq` bumps per arrival; `n` is how many came together.
struct ReviewArrival {
  uint32_t seq;
  uint8_t n;
  char id[16];         // the newest; it is in Snapshot.review
  bool question;
};
struct AddedArrival {
  uint32_t seq;
  uint8_t n;
  char title[112];     // the newest
  char who[28];        // the agent that added them all, empty = you or mixed
};
struct LetGoArrival {
  uint32_t seq;
  uint8_t n;
  char title[112];     // the newest
};

// One day of the week ahead (tomorrow and the six days after).
static const uint8_t MAX_WEEK_TITLES = 6;
struct WeekDay {
  char date[11];       // YYYY-MM-DD
  uint8_t count;       // tasks scheduled or due that day
  bool due;            // a deadline falls on that day
  uint8_t titleN;
  char titles[MAX_WEEK_TITLES][72];
};

// Privacy-safe timed calendar span for the optional solar 24h day ring.
static const uint8_t MAX_DAY_BLOCKS = 32;
struct DayBlock {
  uint16_t startMin;
  uint16_t endMin;
  uint16_t color565;
};

struct Snapshot {
  NetState state = NET_CONNECTING;
  OrbTask tasks[MAX_TASKS];
  uint8_t count = 0;          // open + done, in the day's fixed slot order
  bool doneKnown = false;     // snapshot has been read at least once
  uint16_t openTotal = 0;     // open tasks on Today per the server
  uint16_t doneTodayCount = 0;
  uint16_t letGoTodayCount = 0;
  uint16_t workingCount = 0;
  uint16_t dueTodayCount = 0;
  uint16_t pastDueCount = 0;
  uint8_t reviewCount = 0;         // hand-offs waiting, anywhere
  uint8_t questionCount = 0;       // open questions, anywhere
  ReviewItem review[MAX_REVIEW];   // the Review list, newest first
  uint8_t reviewN = 0;
  ReviewArrival reviewNew = {};
  AddedArrival addedNew = {};
  LetGoArrival letGoNew = {};
  DoingState doing = {};
  WeekDay week[7];
  bool weekValid = false;
  char today[11] = "";        // YYYY-MM-DD in the user's zone, from the server
  uint8_t dailyReviewH = 18;
  uint8_t dailyReviewM = 0;
  uint8_t quietFromH = 23;
  uint8_t quietToH = 7;
  bool dayRing = false;
  uint8_t dayBlockN = 0;
  DayBlock dayBlocks[MAX_DAY_BLOCKS] = {};
  uint16_t accent = 0x3BFA;   // the key color (dark variant), RGB565; OLED-tuned Colorful (#3B7FD6) until known
  uint32_t revision = 0;
  uint32_t fetchedMs = 0;     // millis() of the last good fetch, 0 = never
  bool fetching = false;
  // NET_SETUP
  char setupAp[24] = "";
  char setupPass[12] = "";
  char setupNote[64] = "";
  // NET_PAIRING
  char pairCode[16] = "";
  uint8_t pairQrSize = 0;       // module grid width from /v1/auth/device/start (e.g. 29)
  uint8_t pairQrBits[216] = {}; // bit-packed dark modules (supports up to 41x41)
  // The last thing that went wrong, for a short line on the face.
  char error[64] = "";
  uint32_t errorMs = 0;
  uint32_t seq = 0;           // bumps on every change
};

void netBegin();
// Copies the state when it changed since `have`. Returns true if it copied.
bool netSnapshot(Snapshot *out, uint32_t have);
void netRefreshNow();
void netToggleSetup();
// Marks the task done at once and sends the verb. A failure puts it back.
// On a task in Review this is the accept: the human completes it.
void netComplete(const char *id);
// Gives a hand-off back to the agent, without words.
void netSendBack(const char *id);
// Answers an open question with one of its options.
void netAnswer(const char *id, uint8_t option);
// Starts a server-synced Do session on an open task (DO_SPEC §7.1).
void netStartDo(const char *id);
// Ends the active Do session with "Stop for now" (DO_SPEC §7.1).
void netStopDo(const char *sessionId);
