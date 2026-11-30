// Default server, timing, and brightness settings for the Septena Orb.
// Wi-Fi is set up on the device (provision.cpp), optionally seeded from
// secrets.h (gitignored). The server host can be overridden in NVS
// (namespace "septena", key "host") for self-hosted deployments. Account
// timezone, accent, evening wrap-up time, and quiet hours arrive from
// GET /v1/companion/snapshot (CD5).
#pragma once

#include <stdint.h>

// ---------------- Septena ----------------
#define SEPTENA_HOST "api.septena.app"
// Shown in Septena's device list, and sent as X-Septena-Client.
// The backend allows [\w .()-]{1,40}.
#define SEPTENA_CLIENT "Septena Orb"

// Colorful, OLED-tuned blue (calmer than raw #0A84FF on pure-black AMOLED):
// used under Colorful and before the first snapshot delivers account.accent.dark.
#define BRAND_ACCENT "#3B7FD6"

// ---------------- Time fallback ----------------
// Used only before the first snapshot delivers account.posixTz.
#define TZ_POSIX_FALLBACK "UTC0"

// ---------------- Timing ----------------
static const uint32_t FETCH_EVERY_MS = 30000;   // Snapshot poll when live socket is down
static const uint32_t FETCH_LIVE_MS = 120000;   // Snapshot poll while live socket is up
static const uint32_t FETCH_RETRY_MS = 10000;   // Retry after a failed fetch
static const uint32_t HOLD_COMPLETE_MS = 800;   // Hold the middle this long to act

// ---------------- Brightness ----------------
// 0..255. Quiet hours default to 23:00–07:00 until snapshot delivers account.quietHours.
static const uint8_t BRIGHT_DAY = 170;
static const uint8_t BRIGHT_NIGHT = 28;
static const uint8_t NIGHT_FROM_H = 23;
static const uint8_t NIGHT_TO_H = 7;
