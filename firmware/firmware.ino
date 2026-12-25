// Claude Buddy for Waveshare ESP32-C6-GEEK.
// All code lives in src/. See README.md for build and controls.
#include <U8g2lib.h>
#include <Arduino_GFX_Library.h>
#include "src/app.h"

void setup() { appSetup(); }
void loop()  { appLoop(); }
