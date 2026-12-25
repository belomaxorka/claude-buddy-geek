// Claude Buddy for ESP32-C6-GEEK: main loop, one-button UI, screens.
// Ported from anthropics/claude-desktop-buddy (MIT), src/main.cpp.
#include "app.h"
#include <LittleFS.h>
#include <stdarg.h>
#include "board.h"
#include "version.h"
#include "display.h"
#include "button.h"
#include "ble_bridge.h"
#include "data.h"
#include "buddy.h"
#include "character.h"
#include "stats.h"

const uint16_t HOT   = 0xFA20;
const uint16_t OK_GREEN = 0x07E0;

enum PersonaState { P_SLEEP, P_IDLE, P_BUSY, P_ATTENTION, P_CELEBRATE, P_DIZZY, P_HEART };
static const char* const STATE_NAME[] = {"sleep", "idle", "busy", "attention", "celebrate", "dizzy", "heart"};
enum Page { PG_HOME, PG_STATS, PG_CLAUDE, PG_DEVICE, PG_HELP, PG_COUNT };

static const uint32_t MENU_HOLD_MS   = 600;
static const uint32_t DENY_HOLD_MS   = 800;
static const uint32_t PROMPT_ARM_MS  = 500;      // ignore presses right after a prompt pops up
static const uint32_t RESEND_MS      = 8000;     // prompt still there: let the user answer again
static const uint32_t MENU_IDLE_MS   = 15000;
static const uint32_t AUTO_OFF_MS    = 5 * 60000UL;
static const uint32_t FRAME_MS       = 60;
static const uint8_t  SPECIES_GIF    = 0xFF;

static TamaState tama;
static OneKey    key;
static bool      btOk = false;

bool buddyMode = true;       // false = GIF character. xfer.h flips these.
bool gifAvailable = false;

static uint8_t  page = PG_HOME;
static bool     menuOpen = false, resetMenu = false;
static uint8_t  menuSel = 0;
static uint32_t menuTouched = 0;
static uint8_t  armedReset = 0xFF;
static bool     screenOff = false;
static uint32_t screenOffAt = 0, lastActive = 0;
static PersonaState oneShot = P_IDLE;
static uint32_t oneShotUntil = 0;

// Prompt being shown, and the answer we gave.
static char     shownPrompt[sizeof(tama.promptId)] = "";
static uint32_t promptSince = 0, sentAt = 0;
static bool     answered = false, answerDelivered = false, answerAllow = false;
// What was on screen when the current press began.
static char     pressPrompt[sizeof(tama.promptId)] = "";

// ---------------------------------------------------------------- helpers

// Claude waits for a decision, but the app sent no prompt: it only forwards
// requests that are fully visible here (short, ASCII, no hidden arguments).
static bool waitingOnPc() { return tama.sessionsWaiting && !tama.promptId[0]; }

static bool promptOpen() { return tama.promptId[0] && !answered; }

static void playOnce(PersonaState s, uint32_t ms) { oneShot = s; oneShotUntil = millis() + ms; }

static void wake() {
  lastActive = millis();
  if (!screenOff) return;
  screenOff = false;
  uint32_t slept = (millis() - screenOffAt) / 1000;
  statsOnNapEnd(slept);
  if (slept >= 300) statsOnWake();     // a real rest refills energy
  displayBacklight(settings().bright * 20);
}

static void sleepScreen() {
  screenOff = true;
  screenOffAt = millis();
  menuOpen = resetMenu = false;
  displayBacklight(0);
}

static void sendDecision(const char* id, bool allow) {
  char cmd[140];
  int n = snprintf(cmd, sizeof(cmd), "{\"cmd\":\"permission\",\"id\":\"%s\",\"decision\":\"%s\"}\n",
                   id, allow ? "once" : "deny");
  answered = true;
  answerAllow = allow;
  sentAt = millis();
#ifdef BUDDY_TEST
  Serial.printf("TEST-DECISION %s", cmd);
#endif
  if (dataDemo()) { answerDelivered = true; if (allow) playOnce(P_HEART, 2000); return; }
#ifdef BUDDY_TEST
  if (testUsbOnly) { answerDelivered = true; return; }
#endif
  answerDelivered = bleWrite((const uint8_t*)cmd, n) == (size_t)n;
  if (!answerDelivered) return;
  uint32_t took = (millis() - promptSince) / 1000;
  if (allow) { statsOnApproval(took); if (took < 5) playOnce(P_HEART, 2000); }
  else statsOnDenial();
}

static void nextPet() {
  uint8_t n = buddySpeciesCount();
  if (!buddyMode) { buddyMode = true; buddySetSpeciesIdx(0); speciesIdxSave(0); }
  else if (buddySpeciesIdx() + 1 >= n && gifAvailable) { buddyMode = false; speciesIdxSave(SPECIES_GIF); }
  else buddyNextSpecies();
  petClear(0x0000);
  buddyInvalidate();
  characterInvalidate();
}

// Pick the layout for what is on screen now. Redraws only on a change.
static void syncLayout(bool force = false) {
  static uint8_t curRot = 0xFF; static bool curWide = false;
  bool wide = menuOpen || page != PG_HOME || tama.promptId[0] || waitingOnPc();
  uint8_t rot = settings().rot;
  if (!force && rot == curRot && wide == curWide) return;
  curRot = rot; curWide = wide;
  displayLayout(rot, wide);
  buddyRelayout();
  characterRelayout();
}

// ---------------------------------------------------------------- panel text

// Two Cyrillic-capable fonts: 6x12 on wide panels, 5x8 next to the big pet.
static int cw, lh, base, penY;
static void useFont(bool big) {
  if (big) { spr.setFont(u8g2_font_6x12_t_cyrillic); cw = 6; lh = 12; base = 9; }
  else     { spr.setFont(u8g2_font_5x8_t_cyrillic);  cw = 5; lh = 9;  base = 7; }
  spr.setUTF8Print(true);
  spr.setTextSize(1);
}
static int cols() { return (panelArea.w - 6) / cw; }
static int panelBottom() { return panelArea.y + panelArea.h; }

static int utf8Len(const char* s) {
  int n = 0;
  for (; *s; s++) if (((uint8_t)*s & 0xC0) != 0x80) n++;
  return n;
}
static void textAt(int x, int y, uint16_t col, const char* s) {
  spr.setTextColor(col);
  spr.setCursor(x, y + base);
  spr.print(s);
}
static void line(uint16_t col, const char* fmt, ...) {
  char b[96];
  va_list a; va_start(a, fmt); vsnprintf(b, sizeof(b), fmt, a); va_end(a);
  textAt(panelArea.x + 3, penY, col, b);
  penY += lh;
}
static void title(const char* name) {
  const Palette& p = characterPalette();
  textAt(panelArea.x + 3, penY, p.body, name);
  char n[8]; snprintf(n, sizeof(n), "%d/%d", page + 1, PG_COUNT);
  textAt(panelArea.x + panelArea.w - 3 - cw * strlen(n), penY, p.textDim, n);
  penY += lh + 2;
}

// Word-wrap UTF-8 text and print up to maxRows rows. Long words are broken.
// Returns rows used; sets *cut when text was left over.
static int wrapPrint(const char* s, int maxRows, uint16_t col, bool* cut) {
  int width = cols(), rows = 0;
  while (*s && rows < maxRows) {
    while (*s == ' ') s++;
    const char* end = s; const char* lastSpace = nullptr; int n = 0;
    while (*end && *end != '\n' && n < width) {
      if (*end == ' ') lastSpace = end;
      end++;
      while (((uint8_t)*end & 0xC0) == 0x80) end++;
      n++;
    }
    if (*end && *end != '\n' && *end != ' ' && lastSpace) end = lastSpace;
    char b[128];
    size_t len = min((size_t)(end - s), sizeof(b) - 1);
    memcpy(b, s, len); b[len] = 0;
    textAt(panelArea.x + 3, penY, col, b);
    penY += lh; rows++;
    s = end;
    if (*s == '\n') s++;
  }
  while (*s == ' ' || *s == '\n') s++;
  if (cut) *cut = *s != 0;
  return rows;
}

static void bigCentered(const char* s, uint8_t size, int cx, int y, uint16_t col) {
  spr.setFont();
  spr.setUTF8Print(false);
  spr.setTextSize(size);
  spr.setTextColor(col);
  spr.setCursor(cx - (int)strlen(s) * 6 * size / 2, y);
  spr.print(s);
}

// ---------------------------------------------------------------- screens

static void drawPrompt(uint32_t now) {
  const Palette& p = characterPalette();
  const int x = panelArea.x + 3, footY = panelBottom() - lh - 5;
  useFont(true);
  penY = panelArea.y + 3;
  uint32_t waited = (now - promptSince) / 1000;
  line(waited >= 10 ? HOT : p.textDim, "Allow this?  %lus", (unsigned long)waited);

  if (utf8Len(tama.promptTool) * 12 <= panelArea.w - 6) {
    spr.setTextSize(2);
    spr.setTextColor(p.text);
    spr.setCursor(x, penY + 18);
    spr.print(tama.promptTool);
    spr.setTextSize(1);
    penY += 24;
  } else {
    wrapPrint(tama.promptTool, 2, p.text, nullptr);
  }

  // The command. If it does not fit, say so: never approve what you can't see.
  int rows = max(1, (footY - penY) / lh);
  bool cut = false;
  int probe = penY;
  wrapPrint(tama.promptHint, rows, p.text, &cut);
  if (cut || tama.promptCut) {
    int y = probe + (rows - 1) * lh;
    spr.fillRect(panelArea.x, y, panelArea.w, lh, p.bg);
    textAt(x, y, HOT, "...cut, see the PC");
  }

  if (answered) {
    textAt(x, footY + 2, answerDelivered ? p.textDim : HOT,
           !answerDelivered ? "not sent: no link" : answerAllow ? "allowed, sent" : "denied, sent");
    return;
  }
  uint8_t prog = key.progress(now, DENY_HOLD_MS);
  if (prog > 15 && !strcmp(pressPrompt, tama.promptId)) {
    textAt(x, footY + 2, HOT, "keep holding: deny");
    spr.fillRect(x, panelBottom() - 3, (panelArea.w - 6) * prog / 100, 3, HOT);
  } else {
    textAt(x, footY + 2, OK_GREEN, "tap: yes");
    const char* no = "hold: no";
    textAt(panelArea.x + panelArea.w - 3 - cw * strlen(no), footY + 2, HOT, no);
  }
}

static void drawWaitingOnPc() {
  const Palette& p = characterPalette();
  useFont(true);
  penY = panelArea.y + 3;
  line(HOT, "Claude is waiting");
  penY += 4;
  wrapPrint("This request can't be shown here in full.", 3, p.text, nullptr);
  penY += 4;
  line(OK_GREEN, "Answer on the PC");
  if (tama.sessionsWaiting > 1) line(p.textDim, "%u requests", tama.sessionsWaiting);
}

static void drawHome() {
  const Palette& p = characterPalette();
  useFont(false);
  penY = panelArea.y + 3;

  if (!tama.connected) {
    bool linked = bleConnected();
    line(linked ? OK_GREEN : HOT, linked ? "Linked, waiting" : "No Claude yet");
    line(p.text, "%s", bleName());
    penY += 4;
    if (!btOk) { line(HOT, "Bluetooth failed"); return; }
    if (!linked) {
      line(p.textDim, "In Claude, open");
      line(p.textDim, "Developer >");
      line(p.textDim, "Hardware Buddy");
      line(p.textDim, "and press Connect");
    }
    penY += 4;
    line(p.textDim, "hold: menu");
    return;
  }

  if (tama.sessionsRunning) line(OK_GREEN, "%u working", tama.sessionsRunning);
  else line(p.textDim, "%u open, idle", tama.sessionsTotal);

  if (!tama.sessionsRunning && clockValid()) {
    struct tm t; clockNow(&t);
    char hm[8]; snprintf(hm, sizeof(hm), "%02d:%02d", t.tm_hour, t.tm_min);
    bigCentered(hm, 3, panelArea.x + panelArea.w / 2, penY + 3, p.text);
    useFont(false);
    penY += 32;
  } else {
    penY += 3;
  }

  if (!tama.nLines) { wrapPrint(tama.msg, 3, p.text, nullptr); return; }
  // Newest first. The app documents that order, but entries carry HH:MM, so
  // check rather than trust it.
  bool rev = tama.nLines > 1 && strncmp(tama.lines[0], tama.lines[tama.nLines - 1], 5) < 0;
  for (uint8_t i = 0; i < tama.nLines; i++) {
    int left = (panelBottom() - penY) / lh;
    if (left <= 0) break;
    wrapPrint(tama.lines[rev ? tama.nLines - 1 - i : i], min(left, 3), i ? p.textDim : p.text, nullptr);
  }
}

static void bar(const char* label, int n, int total, uint16_t col) {
  const Palette& p = characterPalette();
  textAt(panelArea.x + 3, penY, p.textDim, label);
  int x0 = panelArea.x + 3 + 7 * cw, w = (panelArea.x + panelArea.w - 4 - x0) / total;
  for (int i = 0; i < total; i++) {
    if (i < n) spr.fillRect(x0 + i * w, penY + 2, w - 2, 7, col);
    else       spr.drawRect(x0 + i * w, penY + 2, w - 2, 7, p.textDim);
  }
  penY += lh + 1;
}
static void tokenLine(const char* label, uint32_t v) {
  const Palette& p = characterPalette();
  if (v >= 1000000)   line(p.textDim, "%s %lu.%luM", label, v / 1000000UL, (v / 100000UL) % 10);
  else if (v >= 1000) line(p.textDim, "%s %lu.%luK", label, v / 1000UL, (v / 100UL) % 10);
  else                line(p.textDim, "%s %lu", label, (unsigned long)v);
}

static void drawStats() {
  const Palette& p = characterPalette();
  title(petName());
  bar("mood", statsMoodTier(), 4, HOT);
  bar("fed", statsFedProgress(), 10, p.body);
  bar("energy", statsEnergyTier(), 5, 0x07FF);
  line(p.text, "level %u", stats().level);
  line(p.textDim, "allowed %u", stats().approvals);
  line(p.textDim, "denied  %u", stats().denials);
  tokenLine("tokens ", stats().tokens);
  tokenLine("today  ", tama.tokensToday);
}

static void drawClaude() {
  const Palette& p = characterPalette();
  title("Claude");
  line(p.text, "sessions %u", tama.sessionsTotal);
  line(p.text, "working  %u", tama.sessionsRunning);
  line(p.text, "waiting  %u", tama.sessionsWaiting);
  bool sec = bleSecure();
  line(sec ? OK_GREEN : HOT, "link     %s", sec ? "encrypted" : bleConnected() ? "not paired" : "none");
  if (tama.connected) line(p.textDim, "last msg %lus ago", (millis() - tama.lastUpdated) / 1000UL);
  if (ownerName()[0]) line(p.textDim, "owner    %s", ownerName());
}

static void drawDevice() {
  const Palette& p = characterPalette();
  title("Device");
  uint32_t up = millis() / 1000;
  line(p.text, "%s", bleName());
  line(p.textDim, "fw     %s", BUDDY_VERSION);
  line(p.textDim, "chip   %s", ESP.getChipModel());
  line(p.textDim, "temp   %d C", (int)temperatureRead());
  line(p.textDim, "uptime %luh %02lum", up / 3600UL, (up / 60UL) % 60);
  line(p.textDim, "free   %lu KB", (unsigned long)ESP.getFreeHeap() / 1024);
  line(p.textDim, "pet    %s", buddyMode ? buddySpeciesName() : "custom GIF");
}

static void drawHelp() {
  const Palette& p = characterPalette();
  title("Help");
  line(p.text, "BOOT button");
  line(p.textDim, " tap:  next screen");
  line(p.textDim, " hold: menu");
  line(p.text, "Claude asks");
  line(OK_GREEN, " tap:  allow once");
  line(HOT, " hold: deny");
  line(p.text, "Menu");
  line(p.textDim, " tap: next  hold: ok");
}

// ---------------------------------------------------------------- menu

enum { M_BRIGHT, M_ROTATE, M_PET, M_FLASH, M_AUTOOFF, M_DEMO, M_OFF, M_RESET, M_CLOSE, M_COUNT };
enum { R_UNPAIR, R_CHAR, R_ALL, R_BACK, R_COUNT };

static void menuLabel(uint8_t i, char* b, size_t n) {
  const Settings& s = settings();
  if (resetMenu) {
    static const char* const R[] = {"forget pairing", "delete GIF pet", "erase everything", "back"};
    snprintf(b, n, "%s", armedReset == i ? "hold again: sure?" : R[i]);
    return;
  }
  switch (i) {
    case M_BRIGHT:  snprintf(b, n, "brightness %u/5", s.bright); break;
    case M_ROTATE:  snprintf(b, n, "rotate %u/4", s.rot + 1); break;
    case M_PET:     snprintf(b, n, "pet: %s", buddyMode ? buddySpeciesName() : "GIF"); break;
    case M_FLASH:   snprintf(b, n, "flash alert %s", s.flash ? "on" : "off"); break;
    case M_AUTOOFF: snprintf(b, n, "auto off %s", s.autoOff ? "on" : "off"); break;
    case M_DEMO:    snprintf(b, n, "demo %s", dataDemo() ? "on" : "off"); break;
    case M_OFF:     snprintf(b, n, "screen off"); break;
    case M_RESET:   snprintf(b, n, "reset..."); break;
    default:        snprintf(b, n, "close"); break;
  }
}

static void drawMenu() {
  const Palette& p = characterPalette();
  useFont(true);
  penY = panelArea.y + 3;
  line(p.body, resetMenu ? "Reset" : "Menu");
  penY += 2;
  uint8_t count = resetMenu ? R_COUNT : M_COUNT;
  int rows = (panelBottom() - lh - 4 - penY) / lh;
  int first = constrain((int)menuSel - rows + 1, 0, max(0, count - rows));
  for (int i = first; i < count && i < first + rows; i++) {
    char b[40]; menuLabel(i, b, sizeof(b));
    bool sel = i == menuSel;
    line(armedReset == i ? HOT : sel ? p.text : p.textDim, "%s %s", sel ? ">" : " ", b);
  }
  penY = panelBottom() - lh - 1;
  line(p.textDim, "tap: next hold: ok");
}

static void wipeCharacters() {
  characterClose();
  _xWipeAllChars();
}

static void resetAction(uint8_t i) {
  if (i == R_BACK) { resetMenu = false; menuSel = M_RESET; armedReset = 0xFF; return; }
  if (armedReset != i) { armedReset = i; return; }
  if (i == R_UNPAIR) bleClearBonds();
  if (i == R_CHAR) wipeCharacters();
  if (i == R_ALL) {
    _prefs.begin("buddy", false); _prefs.clear(); _prefs.end();
    characterClose();
    LittleFS.format();
    bleClearBonds();
  }
  delay(300);
  ESP.restart();
}

static void menuSelect() {
  if (resetMenu) { resetAction(menuSel); return; }
  Settings& s = settings();
  switch (menuSel) {
    case M_BRIGHT:  s.bright = s.bright % 5 + 1; displayBacklight(s.bright * 20); break;
    case M_ROTATE:  s.rot = (s.rot + 1) & 3; break;
    case M_PET:     nextPet(); return;
    case M_FLASH:   s.flash = !s.flash; break;
    case M_AUTOOFF: s.autoOff = !s.autoOff; break;
    case M_DEMO:    dataSetDemo(!dataDemo()); menuOpen = false; page = PG_HOME; return;
    case M_OFF:     sleepScreen(); return;
    case M_RESET:   resetMenu = true; menuSel = R_BACK; armedReset = 0xFF; return;
    default:        menuOpen = false; return;
  }
  settingsSave();
}

// ---------------------------------------------------------------- input

static void handleButton(uint32_t now) {
  BtnEvent e = key.poll(now, promptOpen() ? DENY_HOLD_MS : MENU_HOLD_MS);
  if (e == BTN_NONE) return;

  if (e == BTN_PRESS) {
    // A press only counts as an answer if this exact prompt was already
    // readable when the finger went down.
    pressPrompt[0] = 0;
    if (screenOff) { wake(); key.cancel(); return; }
    lastActive = menuTouched = now;
    if (blePasskey()) { key.cancel(); return; }
    if (promptOpen()) {
      if (now - promptSince < PROMPT_ARM_MS) key.cancel();
      else strcpy(pressPrompt, tama.promptId);
    }
    return;
  }

  if (tama.promptId[0]) {
    if (promptOpen() && pressPrompt[0] && !strcmp(pressPrompt, tama.promptId))
      sendDecision(tama.promptId, e == BTN_TAP);
    return;
  }
  if (pressPrompt[0]) return;          // the prompt went away mid-press

  menuTouched = now;
  if (menuOpen) {
    if (e == BTN_HOLD) { menuSelect(); return; }
    menuSel = (menuSel + 1) % (resetMenu ? R_COUNT : M_COUNT);
    armedReset = 0xFF;
  } else if (e == BTN_HOLD) {
    menuOpen = true; resetMenu = false; menuSel = 0; armedReset = 0xFF;
  } else {
    page = (page + 1) % PG_COUNT;
  }
}

static void trackPrompt(uint32_t now) {
  if (strcmp(tama.promptId, shownPrompt) != 0) {
    strcpy(shownPrompt, tama.promptId);
    answered = false;
    promptSince = now;
    if (tama.promptId[0]) { menuOpen = resetMenu = false; page = PG_HOME; wake(); }
    // A press in progress belonged to whatever was there before.
    key.cancel();
  }
  static bool wasWaiting = false;
  if (waitingOnPc() && !wasWaiting) { menuOpen = resetMenu = false; page = PG_HOME; wake(); }
  wasWaiting = waitingOnPc();
  if (answered && tama.promptId[0]) {
    if (dataDemo()) { if (now - sentAt > 1200) dataDemoNext(); }
    else if (now - sentAt > RESEND_MS) answered = false;
  }
}

static PersonaState mood(uint32_t now) {
  if (promptOpen()) return P_ATTENTION;
  if ((int32_t)(oneShotUntil - now) > 0) return oneShot;
  if (!tama.connected) return P_SLEEP;
  if (tama.sessionsWaiting) return P_ATTENTION;
  if (tama.recentlyCompleted) return P_CELEBRATE;
  if (tama.sessionsRunning) return P_BUSY;
  return P_IDLE;
}

// ---------------------------------------------------------------- render

static void drawPasskey() {
  const Palette& p = characterPalette();
  spr.fillScreen(0x0000);
  int cx = spr.width() / 2, cy = spr.height() / 2;
  char b[8]; snprintf(b, sizeof(b), "%06lu", (unsigned long)blePasskey());
  bigCentered("Pairing code", 1, cx, cy - 34, p.textDim);
  bigCentered(b, 3, cx, cy - 12, p.text);
  bigCentered("type it on the PC", 1, cx, cy + 26, p.textDim);
}

static void render(uint32_t now) {
  static bool hadPasskey = false;
  if (blePasskey()) { hadPasskey = true; drawPasskey(); displayPush(); return; }
  syncLayout(hadPasskey);
  hadPasskey = false;

  PersonaState st = mood(now);
  if (xferActive()) petClear(0x0000);
  else if (buddyMode || !characterLoaded()) buddyTick(st);
  else { characterSetState(st); characterTick(); }

  const Palette& p = characterPalette();
  spr.fillRect(panelArea.x, panelArea.y, panelArea.w, panelArea.h, p.bg);
  useFont(true);
  penY = panelArea.y + 3;
  if (tama.promptId[0]) drawPrompt(now);
  else if (xferActive()) {
    line(p.text, "Installing pet");
    line(p.textDim, "%lu / %lu KB", xferProgress() / 1024UL, xferTotal() / 1024UL);
  }
  else if (menuOpen) drawMenu();
  else switch (page) {
    case PG_HOME:   if (waitingOnPc()) drawWaitingOnPc(); else drawHome(); break;
    case PG_STATS:  drawStats(); break;
    case PG_CLAUDE: drawClaude(); break;
    case PG_DEVICE: drawDevice(); break;
    default:        drawHelp(); break;
  }
  // Show how much longer to hold, so a hold isn't released early as a tap.
  if (!tama.promptId[0]) {
    uint8_t prog = key.progress(now, MENU_HOLD_MS);
    if (prog > 25) spr.fillRect(panelArea.x, panelBottom() - 3, panelArea.w * prog / 100, 3, p.body);
  }
  if ((promptOpen() || (waitingOnPc() && page == PG_HOME && !menuOpen)) && settings().flash && (now / 400) % 2)
    spr.drawRect(panelArea.x, panelArea.y, panelArea.w, panelArea.h, HOT);
  displayPush();
}

#ifdef BUDDY_TEST
// {"cmd":"btn","ms":100} presses the button, {"cmd":"shot"} dumps the frame,
// {"cmd":"state"} prints the UI state. Never compiled into a release.
bool testCommand(JsonDocument& doc) {
  const char* c = doc["cmd"];
  if (!c) return false;
  if (!strcmp(c, "btn")) { key.virtualPress(doc["ms"] | 100); return true; }
  if (!strcmp(c, "drop_id")) {         // look like a 0.1.0 stick: bonds, no stored address
    _prefs.begin("ble_id", false); _prefs.clear(); _prefs.end();
    ESP.restart();
  }
  if (!strcmp(c, "usb_only")) { testUsbOnly = true; return true; }
  if (!strcmp(c, "set_rot")) { settings().rot = doc["rot"] | 1; return true; }
  if (!strcmp(c, "demo")) { dataSetDemo(doc["on"] | false); return true; }
  if (!strcmp(c, "state")) {
    Serial.printf("TEST-STATE page=%u menu=%d sel=%u reset=%d off=%d prompt=%s answered=%d mood=%s heap=%lu min=%lu\n",
                  page, menuOpen, menuSel, resetMenu, screenOff, tama.promptId, answered,
                  STATE_NAME[mood(millis())], (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap());
    return true;
  }
  if (!strcmp(c, "shot")) {
    Serial.setTxTimeoutMs(500);
    Serial.printf("TEST-SHOT %d %d %d\n", LCD_NATIVE_W, LCD_NATIVE_H, settings().rot);
    const uint8_t* f = (const uint8_t*)spr.getFramebuffer();
    for (size_t i = 0; i < LCD_NATIVE_W * LCD_NATIVE_H * 2; i += 270) {
      char h[541];
      for (int j = 0; j < 270; j++) sprintf(h + j * 2, "%02x", f[i + j]);
      Serial.println(h);
    }
    Serial.println("TEST-END");
    Serial.setTxTimeoutMs(5);
    return true;
  }
  return false;
}
#endif

// ---------------------------------------------------------------- entry

void appSetup() {
#ifdef BUDDY_TEST
  Serial.setRxBufferSize(8192);        // injected snapshots are long
#endif
  Serial.begin(115200);
  Serial.setTxTimeoutMs(5);            // never stall when no one reads USB
  key.begin(PIN_BUTTON);
  if (!displayBegin()) Serial.println("[lcd] init failed");
  statsLoad();
  settingsLoad();
  petNameLoad();
  buddyInit();

  displayLayout(settings().rot, false);
  bigCentered("Hello!", 3, spr.width() / 2, spr.height() / 2 - 12, characterPalette().body);
  displayPush();
  displayBacklight(settings().bright * 20);

  characterInit(nullptr);
  gifAvailable = characterLoaded();
  buddyMode = !(gifAvailable && speciesIdxLoad() == SPECIES_GIF);

  btOk = bleInit();

  delay(800);
  syncLayout(true);
  lastActive = millis();
  Serial.printf("[buddy] %s ready, heap %lu\n", BUDDY_VERSION, (unsigned long)ESP.getFreeHeap());
}

void appLoop() {
  uint32_t now = millis();
  blePoll();
  dataPoll(&tama);
  trackPrompt(now);
  if (statsPollLevelUp()) playOnce(P_CELEBRATE, 3000);
  handleButton(now);

  if (menuOpen && now - menuTouched > MENU_IDLE_MS) menuOpen = resetMenu = false;

  static bool wasLinked = false;
  bool linked = tama.connected || bleConnected() || blePasskey();
  if (linked && !wasLinked) wake();
  wasLinked = linked;
  if (linked) lastActive = now;
  if (!screenOff && settings().autoOff && (int32_t)(now - lastActive) > (int32_t)AUTO_OFF_MS) sleepScreen();

  static uint32_t lastFrame = 0;
  if (!screenOff && now - lastFrame >= FRAME_MS) { lastFrame = now; render(now); }
  delay(5);
}
