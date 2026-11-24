// Where the data comes from, how often, how bright, which time zone.
// Wi-Fi is set up on the device (provision.cpp), optionally seeded from
// secrets.h (gitignored). The Septena account is paired on the device too:
// it shows a code, you approve it in Septena.
#pragma once

#include <stdint.h>

// ---------------- Septena ----------------
#define SEPTENA_HOST "api.septena.app"
// Shown in Septena's device list, and sent as X-Septena-Client.
// The backend allows [\w .()-]{1,40}.
#define SEPTENA_CLIENT "Septena Orb"

// Persimmon, dark appearance (septena registry/tokens.json): the key color
// under Colorful.
#define BRAND_ACCENT "#FF7738"

// ---------------- Time ----------------
// The IANA zone decides what "today" means on the server (X-Septena-TimeZone).
// The POSIX string drives the clock on the face. Keep the two in step.
#define TZ_IANA "Europe/Amsterdam"
#define TZ_POSIX "CET-1CEST,M3.5.0,M10.5.0/3"

// ---------------- Timing ----------------
static const uint32_t FETCH_EVERY_MS = 30000;   // Today and Review
static const uint32_t FETCH_LIVE_MS = 120000;   // the same, while the live socket says when
static const uint32_t FETCH_RETRY_MS = 10000;   // after a failed fetch
static const uint32_t EXTRAS_EVERY_MS = 120000; // Week ahead
static const uint32_t HOLD_COMPLETE_MS = 800;   // hold the middle this long to complete

// ---------------- Brightness ----------------
// 0..255. Night is local time, the from-hour inclusive, the to-hour exclusive.
static const uint8_t BRIGHT_DAY = 170;
static const uint8_t BRIGHT_NIGHT = 28;
static const uint8_t NIGHT_FROM_H = 23;
static const uint8_t NIGHT_TO_H = 7;
