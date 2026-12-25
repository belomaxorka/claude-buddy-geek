#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>
#include <time.h>
#include "ble_bridge.h"
#include "xfer.h"

#ifdef BUDDY_TEST
bool testCommand(JsonDocument& doc);
#endif

// Wire protocol: newline-delimited JSON from the Claude desktop app. See
// REFERENCE.md in anthropics/claude-desktop-buddy. Include from one file only.

struct TamaState {
  uint8_t  sessionsTotal;
  uint8_t  sessionsRunning;
  uint8_t  sessionsWaiting;
  bool     recentlyCompleted;
  uint32_t tokensToday;
  uint32_t lastUpdated;
  char     msg[64];
  bool     connected;
  char     lines[8][160];
  uint8_t  nLines;
  char     promptId[64];      // pending permission request; empty = none
  char     promptTool[40];
  char     promptHint[400];
  bool     promptCut;         // the hint did not fit promptHint
};

static uint32_t _lastLiveMs = 0;
static uint32_t _lastBtByteMs = 0;
static bool     _demoMode = false;
static uint8_t  _demoIdx  = 0;
static uint32_t _demoNext = 0;

struct _Fake { const char* n; uint8_t t, r, w; bool c; uint32_t tok; };
static const _Fake _FAKES[] = {
  {"idle", 1, 0, 0, false, 12000},       {"busy", 4, 3, 0, false, 89000},
  {"approval", 2, 1, 1, false, 45000},   {"completed", 1, 0, 0, true, 142000},
};
static const uint8_t _N_FAKES = sizeof(_FAKES) / sizeof(_FAKES[0]);
#define DEMO_PROMPT_ID "demo"

inline void dataSetDemo(bool on) { _demoMode = on; _demoIdx = 0; _demoNext = millis() + 8000; }
inline bool dataDemo() { return _demoMode; }
inline void dataDemoNext() { _demoIdx = (_demoIdx + 1) % _N_FAKES; _demoNext = millis() + 8000; }

inline bool dataConnected() { return _lastLiveMs != 0 && (millis() - _lastLiveMs) <= 30000; }
inline bool dataBtActive()  { return _lastBtByteMs != 0 && (millis() - _lastBtByteMs) <= 15000; }

// Copy at most cap-1 bytes without splitting a UTF-8 character.
// Returns true if something was cut.
static bool copyUtf8(char* dst, size_t cap, const char* src) {
  if (!src) src = "";
  size_t n = strlen(src);
  bool cut = n >= cap;
  if (cut) {
    n = cap - 1;
    while (n && ((uint8_t)src[n] & 0xC0) == 0x80) n--;
  }
  memcpy(dst, src, n);
  dst[n] = 0;
  return cut;
}

// --- Clock: no RTC on this board, so count from the last time sync --------
static uint32_t _clkEpoch = 0, _clkAt = 0;
inline bool clockValid() { return _clkEpoch != 0; }
inline void clockNow(struct tm* out) {
  time_t t = (time_t)_clkEpoch + (millis() - _clkAt) / 1000;
  gmtime_r(&t, out);
}

static void _applyJson(const char* line, TamaState* out) {
  JsonDocument doc;
  if (deserializeJson(doc, line)) return;
#ifdef BUDDY_TEST
  if (testCommand(doc)) return;
#endif
  if (xferCommand(doc)) { _lastLiveMs = millis(); return; }

  JsonArray t = doc["time"];
  if (!t.isNull() && t.size() == 2) {
    _clkEpoch = t[0].as<uint32_t>() + t[1].as<int32_t>();
    _clkAt = millis();
    _lastLiveMs = millis();
    return;
  }

  // One-shot events ("evt":"turn") are not snapshots. Treating them as one
  // would wipe a prompt that is still waiting.
  if (!doc["evt"].isNull()) { _lastLiveMs = millis(); return; }

  out->sessionsTotal     = doc["total"]     | out->sessionsTotal;
  out->sessionsRunning   = doc["running"]   | out->sessionsRunning;
  out->sessionsWaiting   = doc["waiting"]   | out->sessionsWaiting;
  out->recentlyCompleted = doc["completed"] | false;
  if (doc["tokens"].is<uint32_t>()) statsOnBridgeTokens(doc["tokens"].as<uint32_t>());
  out->tokensToday = doc["tokens_today"] | out->tokensToday;
  if (doc["msg"].is<const char*>()) copyUtf8(out->msg, sizeof(out->msg), doc["msg"]);

  JsonArray la = doc["entries"];
  if (!la.isNull()) {
    uint8_t n = 0;
    for (JsonVariant v : la) {
      if (n >= 8) break;
      copyUtf8(out->lines[n++], sizeof(out->lines[0]), v.as<const char*>());
    }
    out->nLines = n;
  }

  JsonObject pr = doc["prompt"];
  const char* pid = pr["id"];
  if (pid && strlen(pid) < sizeof(out->promptId)) {
    strcpy(out->promptId, pid);
    copyUtf8(out->promptTool, sizeof(out->promptTool), pr["tool"]);
    out->promptCut = copyUtf8(out->promptHint, sizeof(out->promptHint), pr["hint"]);
  } else {
    out->promptId[0] = out->promptTool[0] = out->promptHint[0] = 0;
    out->promptCut = false;
  }
  out->lastUpdated = _lastLiveMs = millis();
}

// Accumulates one line. Lines that outgrow the buffer are dropped whole.
struct _LineBuf {
  char   buf[4800];
  size_t len = 0;
  bool   over = false;
  void put(char c, TamaState* out) {
    if (c == '\n' || c == '\r') {
      buf[len] = 0;
      if (len && !over && buf[0] == '{') _applyJson(buf, out);
      len = 0; over = false;
    } else if (len < sizeof(buf) - 1) {
      buf[len++] = c;
    } else {
      over = true;
    }
  }
};
static _LineBuf _btLine;
#ifdef BUDDY_TEST
static _LineBuf _usbLine;
static bool testUsbOnly = false;   // ignore the real app while a test drives us
#endif

inline void dataPoll(TamaState* out) {
  uint32_t now = millis();

#ifdef BUDDY_TEST
  // Test builds only: accept snapshots over USB. A release build must not,
  // or any program on the PC could draw a fake prompt over a real one.
  while (Serial.available()) _usbLine.put((char)Serial.read(), out);
#endif

  while (bleAvailable()) {
    int c = bleRead();
    if (c < 0) break;
    _lastBtByteMs = millis();
#ifdef BUDDY_TEST
    if (testUsbOnly) continue;
#endif
    _btLine.put((char)c, out);
  }

  if (_demoMode) {
    const _Fake& s = _FAKES[_demoIdx];
    bool ask = s.w > 0;
    if ((int32_t)(now - _demoNext) >= 0 && !ask) dataDemoNext();
    out->sessionsTotal = s.t; out->sessionsRunning = s.r; out->sessionsWaiting = s.w;
    out->recentlyCompleted = s.c; out->tokensToday = s.tok; out->lastUpdated = now;
    out->connected = true;
    snprintf(out->msg, sizeof(out->msg), "demo: %s", s.n);
    out->nLines = 0;
    strcpy(out->promptId, ask ? DEMO_PROMPT_ID : "");
    strcpy(out->promptTool, ask ? "Bash" : "");
    strcpy(out->promptHint, ask ? "git push origin main" : "");
    out->promptCut = false;
    return;
  }

  out->connected = dataConnected();
  if (!out->connected) {
    out->sessionsTotal = out->sessionsRunning = out->sessionsWaiting = 0;
    out->recentlyCompleted = false;
    out->promptId[0] = 0;       // a prompt we can no longer answer
    out->nLines = 0;
    out->msg[0] = 0;
  }
}
