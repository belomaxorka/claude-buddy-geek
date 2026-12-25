#include "display.h"
#include "board.h"

static Arduino_DataBus* bus =
    new Arduino_ESP32SPI(PIN_LCD_DC, PIN_LCD_CS, PIN_LCD_SCLK, PIN_LCD_MOSI, GFX_NOT_DEFINED);
static Arduino_GFX* lcd =
    new Arduino_ST7789(bus, PIN_LCD_RST, 0, true, LCD_NATIVE_W, LCD_NATIVE_H, 52, 40, 53, 40);

Arduino_Canvas spr(LCD_NATIVE_W, LCD_NATIVE_H, lcd);
Area petArea   = {0, 0, 135, 130};
Area panelArea = {0, 130, 135, 110};
bool petSmall  = false;

bool displayBegin() {
  ledcAttach(PIN_LCD_BL, 5000, 8);
  ledcWrite(PIN_LCD_BL, 0);
  if (!spr.begin(40000000)) return false;
  spr.setTextWrap(false);
  spr.fillScreen(0x0000);
  spr.flush();
  return true;
}

void displayBacklight(uint8_t pct) {
  if (pct > 100) pct = 100;
  ledcWrite(PIN_LCD_BL, (uint32_t)pct * 255 / 100);
}

void displayPush() { spr.flush(); }

void displayLayout(uint8_t rot, bool wide) {
  spr.setRotation(rot & 3);
  petSmall = wide;
  if (rot & 1) {
    petArea   = wide ? Area{0, 0, 80, 135}   : Area{0, 0, 136, 135};
    panelArea = wide ? Area{80, 0, 160, 135} : Area{136, 0, 104, 135};
  } else {
    petArea   = wide ? Area{0, 0, 135, 80}   : Area{0, 0, 135, 130};
    panelArea = wide ? Area{0, 80, 135, 160} : Area{0, 130, 135, 110};
  }
  spr.fillScreen(0x0000);
}

void petClear(uint16_t c) { spr.fillRect(petArea.x, petArea.y, petArea.w, petArea.h, c); }
