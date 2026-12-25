#pragma once
#include <Arduino.h>
#include <U8g2lib.h>
#include <Arduino_GFX_Library.h>

// Off-screen frame. Everything draws here; displayPush() sends it to the LCD.
extern Arduino_Canvas spr;

struct Area { int16_t x, y, w, h; };
extern Area petArea;     // the buddy lives here
extern Area panelArea;   // all text lives here
extern bool petSmall;    // pet at 1x (wide panel) or 2x (home screen)

bool displayBegin();
void displayBacklight(uint8_t pct);
void displayPush();
// rot: 0/2 portrait, 1/3 landscape. Recomputes both areas and clears.
void displayLayout(uint8_t rot, bool widePanel);
void petClear(uint16_t color);
