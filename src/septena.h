// The orb's view of one Septena account: Wi-Fi, the clock, sign-in by code,
// Today and Review, and the complete verb. All network work runs on its own
// task (septena.cpp); the face reads a copy under a mutex.
#pragma once

#include <Arduino.h>
#include <time.h>

enum NetState : uint8_t {
  NET_CONNECTING = 0,   // joining Wi-Fi
  NET_SETUP,            // the Wi-Fi hotspot is open
  NET_NO_TIME,          // on Wi-Fi, waiting for the clock (TLS needs it)
  NET_PAIRING,          // showing a sign-in code
  NET_READY,            // signed in; tasks are valid once fetchedMs != 0
  NET_OFFLINE,          // was online, lost Wi-Fi
};

static const uint8_t MAX_TASKS = 64;

struct OrbTask {
  char id[16];
  char title[112];
  char area[40];        // display name, empty for Inbox
  char deadline[11];    // YYYY-MM-DD or empty
  uint16_t days;        // days carried over on Today
  bool inbox;
  bool starred;
  bool review;          // waits in Review (an agent finished it)
  bool done;            // completed today (server, or this orb in flight)
};

// What the agent said when it handed a task to Review.
static const uint8_t MAX_NOTES = 8;
struct ReviewNote {
  char id[16];
  char text[240];
};

struct Snapshot {
  NetState state = NET_CONNECTING;
  OrbTask tasks[MAX_TASKS];
  uint8_t count = 0;          // open + done, in the day's fixed slot order
  uint16_t openTotal = 0;     // open tasks on Today per the server
  uint8_t reviewCount = 0;
  ReviewNote notes[MAX_NOTES];
  uint8_t noteCount = 0;
  char today[11] = "";        // YYYY-MM-DD in the user's zone, from the server
  uint16_t accent = 0x0C3F;   // the user's accent (dark variant), RGB565; Colorful blue until known
  uint32_t fetchedMs = 0;     // millis() of the last good fetch, 0 = never
  bool fetching = false;
  // NET_SETUP
  char setupAp[24] = "";
  char setupPass[12] = "";
  char setupNote[64] = "";
  // NET_PAIRING
  char pairCode[16] = "";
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
