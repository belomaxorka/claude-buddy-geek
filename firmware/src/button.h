#pragma once
#include <Arduino.h>

// One button, two gestures. TAP fires on release before holdMs; HOLD fires
// while still pressed, once holdMs is reached. PRESS fires on every press so
// the caller can note what was on screen at that moment.
enum BtnEvent { BTN_NONE, BTN_PRESS, BTN_TAP, BTN_HOLD };

class OneKey {
 public:
  void begin(uint8_t pin) { _pin = pin; pinMode(pin, INPUT_PULLUP); }

  BtnEvent poll(uint32_t now, uint32_t holdMs) {
    bool raw = digitalRead(_pin) == LOW;
    if (_virtualUntil) {
      if ((int32_t)(now - _virtualUntil) < 0) raw = true; else _virtualUntil = 0;
    }
    if (raw != _raw) { _raw = raw; _edge = now; }
    bool settled = now - _edge >= 25;
    if (settled && _raw != _down) {
      _down = _raw;
      if (_down) { _t0 = now; _held = false; _cancel = false; return BTN_PRESS; }
      if (!_held && !_cancel) return BTN_TAP;
      return BTN_NONE;
    }
    if (_down && !_held && !_cancel && now - _t0 >= holdMs) { _held = true; return BTN_HOLD; }
    return BTN_NONE;
  }

  // Ignore the rest of the current press.
  void cancel() { _cancel = true; }
  // 0..100, how far a press in progress is towards HOLD.
  uint8_t progress(uint32_t now, uint32_t holdMs) const {
    if (!_down || _held || _cancel) return 0;
    uint32_t d = now - _t0;
    return d >= holdMs ? 100 : (uint8_t)(d * 100 / holdMs);
  }
  void virtualPress(uint32_t ms) { _virtualUntil = millis() + ms; if (!_virtualUntil) _virtualUntil = 1; }

 private:
  uint8_t  _pin = 0;
  bool     _raw = false, _down = false, _held = false, _cancel = false;
  uint32_t _edge = 0, _t0 = 0, _virtualUntil = 0;
};
