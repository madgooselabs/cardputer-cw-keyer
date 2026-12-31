/*
 * CW key -> USB interface  ·  M5Stack Cardputer-Adv (ESP32-S3)
 *
 * Enumerates on the host PC as a COMPOSITE device: a USB HID keyboard AND a
 * USB CDC serial port at the same time. The physical key/paddle routes to one
 * interface at a time, with an optional on-device decoder.
 *
 * Keyer modes (cycle with 'k'):
 *   straight   single contact on G2; you form all timing by hand
 *   paddle     non-iambic: each lever auto-repeats its element, no squeeze
 *   iambic-A   squeeze = alternating elements, no extra element on release
 *   iambic-B   squeeze = alternating elements, one extra element on release
 *
 * Jack (3.5mm TRS):  dit -> G2, dah -> G1, common -> GND.  INPUT_PULLUP, so a
 * closed contact reads LOW. A straight key uses G2 + GND only. Dry contacts,
 * 3.3V logic -- no external voltage.
 *
 * The screen always shows live dits/dahs and decoded letters, and the speaker
 * plays a sidetone -- all independent of the USB output/format selected.
 *
 * On-device controls (Cardputer keyboard; shared scheme with the Zero port):
 *   u        output : HID keyboard -> Serial (CDC) -> off -> WinKeyer
 *   r        send   : RAW keying     <->  decoded text
 *   k        keyer  : straight -> paddle -> iambic-A -> iambic-B
 *   s        sidetone on / off
 *   [  /  ]  WPM down / up
 *   -  /  =  sidetone pitch down / up (200-1200 Hz)
 *   ,  /  .  sidetone volume down / up
 *   y        serial raw signalling : 1/0 bytes <-> line (see note)
 *   h        help screen (',' / '/' page left/right, Esc exits)
 *
 * All settings persist across reboots in NVS (Preferences, "cwkeyer").
 *
 * Serial RAW signalling (y): the portable method is ASCII '1' (key down) /
 * '0' (key up) data bytes -- this is what the CardputerZero port speaks too.
 * A modem-line method (RTS/DCD) would match the Zero's RTS option, but the
 * ESP32-S3 Arduino USB-CDC API exposes no device->host line assertion (and the
 * host DTR/RTS pins are tied to the S3's reset/boot), so "line" here falls back
 * to the '1'/'0' bytes. The selector is kept for parity with the Zero.
 */

#include <M5Cardputer.h>
#include <USB.h>
#include <USBHIDKeyboard.h>
#include <Preferences.h>
#include <string.h>
#include "winkeyer.h"

// ------------------------- user config -------------------------
static const int      DIT_PIN     = 2;     // Grove G2 (Yellow) -- dit paddle / straight key
static const int      DAH_PIN     = 1;     // Grove G1 (White)  -- dah paddle
static const uint8_t  HID_KEYCODE = ' ';   // HID raw-keying output. KEY_LEFT_CTRL also common.
static const uint32_t DEBOUNCE_US = 1500;  // straight-key contact debounce
static int            toneHz      = 700;    // speaker sidetone pitch (live, 200-1200)
static uint8_t        spkVol      = 160;    // speaker volume 0-255 (live)
static int            wpm         = 15;     // 1 dit = 1200/wpm ms
// ---------------------------------------------------------------

USBHIDKeyboard Keyboard;
Preferences    prefs;                       // NVS-backed settings store

// OUT_WINKEYER appended (not inserted) so existing NVS "out" values are stable.
enum OutMode  { OUT_HID, OUT_SERIAL, OUT_OFF, OUT_WINKEYER };
enum KeyerMode { K_STRAIGHT, K_PADDLE, K_IAMBIC_A, K_IAMBIC_B };
enum SerKey   { SK_ASCII, SK_LINE };        // serial raw-keying signalling method

static winkeyer::Keyer wk;                  // WinKeyer host-mode engine (OUT_WINKEYER)

static OutMode   outMode   = OUT_HID;
static KeyerMode keyerMode = K_STRAIGHT;
static SerKey    serKey    = SK_ASCII;      // '1'/'0' bytes (see header note)
static bool      decode    = false;   // what's SENT over USB (display decodes regardless)
static bool      sidetone  = true;

static bool      keyDown    = false;  // logical output-key state
static uint32_t  lastEdgeUs = 0;
static uint32_t  downStartUs = 0, upStartUs = 0;

// --- element / decoder state ---
static char      sym[10];
static int       symLen = 0;
static float     ditMs  = 80.0f;      // adaptive in straight mode; exact baseline for keyer
static bool      letterPending = false, wordPending = false;

// --- paddle keyer state ---
enum KPhase { KP_IDLE, KP_MARK, KP_SPACE };
static KPhase    kPhase = KP_IDLE;
static char      kElem  = 0;          // element in progress: '.' or '-'
static uint32_t  kLenUs = 0;          // current mark length
static bool      ditMem = false, dahMem = false;   // iambic squeeze memory

// --- rolling decoded history (display) ---
static char      outbuf[8];           // ~7 chars fit on one line at CONTENT_TXT=4
static int       outlen = 0;

// --- display geometry ---
static const int SCREEN_ROTATION = 0; // 1 = landscape; use 3 if it reads upside-down
static const int CONTENT_TXT = 4;     // live-element & decoded text size
static const int Y_STAT1 = 2;         // row 1: keyer mode + WPM + key dot
static const int Y_STAT2 = 24;        // row 2: tone + USB status (small, dim)
static const int Y_ELEM  = 48;
static const int Y_DEC   = 86;
static const int Y_HINT  = 120;
static const int ROW_H   = 8 * CONTENT_TXT + 2;   // clear height for a content row

// Help overlay (paged; shown by 'h', paged with ','/'/', exit with Esc/'`').
static bool      showHelp       = false;
static int       helpPage       = 0;
static const int NUM_HELP_PAGES = 2;

struct MorseEntry { const char* code; char ch; };
static const MorseEntry MORSE[] = {
  {".-",'A'},{"-...",'B'},{"-.-.",'C'},{"-..",'D'},{".",'E'},{"..-.",'F'},
  {"--.",'G'},{"....",'H'},{"..",'I'},{".---",'J'},{"-.-",'K'},{".-..",'L'},
  {"--",'M'},{"-.",'N'},{"---",'O'},{".--.",'P'},{"--.-",'Q'},{".-.",'R'},
  {"...",'S'},{"-",'T'},{"..-",'U'},{"...-",'V'},{".--",'W'},{"-..-",'X'},
  {"-.--",'Y'},{"--..",'Z'},
  {"-----",'0'},{".----",'1'},{"..---",'2'},{"...--",'3'},{"....-",'4'},
  {".....",'5'},{"-....",'6'},{"--...",'7'},{"---..",'8'},{"----.",'9'},
  {".-.-.-",'.'},{"--..--",','},{"..--..",'?'},{"-..-.",'/'},{"-...-",'='},
  {".-.-.",'+'},{"-....-",'-'},{"---...",':'},{".--.-.",'@'},{".----.",'\''},
};

static char decodeMorse(const char* code) {
  for (auto &e : MORSE) if (strcmp(e.code, code) == 0) return e.ch;
  return '*';
}

static const char* keyerName() {
  switch (keyerMode) {
    case K_STRAIGHT: return "straight";
    case K_PADDLE:   return "paddle";
    case K_IAMBIC_A: return "iambic-A";
    default:         return "iambic-B";
  }
}

static const char* outName() {
  switch (outMode) { case OUT_HID: return "HID"; case OUT_SERIAL: return "SER";
                     case OUT_WINKEYER: return "WK"; default: return "OFF"; }
}
static const char* serKeyName() { return serKey == SK_ASCII ? "1/0" : "line"; }

// ---------------------- settings persistence ---------------------
// NVS-backed (Preferences namespace "cwkeyer"), so mode/WPM/tone/USB survive
// a reboot -- parity with the CardputerZero port's config file.
static void saveSettings() {
  prefs.putInt ("wpm",   wpm);
  prefs.putUChar("keyer", (uint8_t)keyerMode);
  prefs.putUChar("out",   (uint8_t)outMode);
  prefs.putBool ("dec",   decode);
  prefs.putBool ("tone",  sidetone);
  prefs.putInt ("hz",    toneHz);
  prefs.putUChar("vol",   spkVol);
  prefs.putUChar("ser",   (uint8_t)serKey);
}

static void loadSettings() {
  wpm       = prefs.getInt ("wpm",   wpm);
  keyerMode = (KeyerMode)prefs.getUChar("keyer", (uint8_t)keyerMode);
  outMode   = (OutMode)  prefs.getUChar("out",   (uint8_t)outMode);
  decode    = prefs.getBool("dec",   decode);
  sidetone  = prefs.getBool("tone",  sidetone);
  toneHz    = prefs.getInt ("hz",    toneHz);
  spkVol    = prefs.getUChar("vol",   spkVol);
  serKey    = (SerKey)   prefs.getUChar("ser",   (uint8_t)serKey);
  // clamp, in case an older/garbage NVS value is read back
  if (wpm < 5) wpm = 5; if (wpm > 40) wpm = 40;
  if (keyerMode > K_IAMBIC_B) keyerMode = K_STRAIGHT;
  if (outMode   > OUT_WINKEYER) outMode  = OUT_HID;
  if (toneHz < 200) toneHz = 200; if (toneHz > 1200) toneHz = 1200;
  if (serKey > SK_LINE) serKey = SK_ASCII;
}

// ----------------------------- display -----------------------------
static void drawKeyDot(bool on) {
  M5Cardputer.Display.fillRect(216, 2, 20, 16, on ? RED : BLACK);
}

static void drawElements() {
  auto &d = M5Cardputer.Display;
  d.fillRect(0, Y_ELEM, 240, ROW_H, BLACK);
  d.setTextSize(CONTENT_TXT); d.setTextColor(ORANGE, BLACK); d.setCursor(4, Y_ELEM);
  sym[symLen] = 0;
  d.printf("%s", sym);
}

static void drawDecoded() {
  auto &d = M5Cardputer.Display;
  d.fillRect(0, Y_DEC, 240, ROW_H, BLACK);
  d.setTextSize(CONTENT_TXT); d.setTextColor(CYAN, BLACK); d.setCursor(4, Y_DEC);
  outbuf[outlen] = 0;
  d.printf("> %s", outbuf);
}

static void drawScreen() {
  auto &d = M5Cardputer.Display;
  d.fillScreen(BLACK);
  // row 1: keyer mode (cyan) + WPM (grey); the red key dot sits top-right
  d.setTextSize(2);
  d.setTextColor(CYAN, BLACK);      d.setCursor(4, Y_STAT1);   d.print(keyerName());
  d.setTextColor(LIGHTGREY, BLACK); d.setCursor(150, Y_STAT1); d.printf("%dwpm", wpm);
  // row 2: tone (left) + USB target/content (right), small + dim
  d.setTextSize(1);
  d.setTextColor(DARKGREY, BLACK);  d.setCursor(4, Y_STAT2);
  if (sidetone) d.printf("%dHz v%d", toneHz, spkVol);
  else          d.print("muted");
  d.setCursor(150, Y_STAT2);
  if (outMode == OUT_OFF)                    d.print("USB off");
  else if (outMode == OUT_WINKEYER)          d.print("USB WK");
  else if (outMode == OUT_SERIAL && !decode) d.printf("SER raw %s", serKeyName());
  else                                       d.printf("%s %s", outName(), decode ? "dec" : "raw");
  // footer
  d.setTextColor(DARKGREY, BLACK);  d.setCursor(4, Y_HINT);    d.print("H  help");
  drawElements();
  drawDecoded();
  drawKeyDot(keyDown);
}

// Paged help overlay — same key legend as the Zero port, sized for 240x135.
static void drawHelp() {
  auto &d = M5Cardputer.Display;
  d.fillScreen(BLACK);
  d.setTextSize(2);
  d.setTextColor(CYAN, BLACK); d.setCursor(4, 2);
  d.printf("Help %d/%d", helpPage + 1, NUM_HELP_PAGES);
  d.setTextSize(1);
  int y = 34;
  if (helpPage == 0) {
    const char* keys[] = {"k", "[ ]", "- =", ", .", "s"};
    const char* desc[] = {"keyer mode", "WPM down / up", "tone pitch", "tone volume", "mute tone"};
    for (int i = 0; i < 5; i++) {
      d.setTextColor(CYAN, BLACK);      d.setCursor(8,  y); d.print(keys[i]);
      d.setTextColor(LIGHTGREY, BLACK); d.setCursor(70, y); d.print(desc[i]);
      y += 16;
    }
  } else {
    const char* keys[] = {"u", "r", "y"};
    const char* desc[] = {"USB output", "decoded / raw", "serial keying"};
    for (int i = 0; i < 3; i++) {
      d.setTextColor(CYAN, BLACK);      d.setCursor(8,  y); d.print(keys[i]);
      d.setTextColor(LIGHTGREY, BLACK); d.setCursor(70, y); d.print(desc[i]);
      y += 16;
    }
  }
  d.setTextColor(DARKGREY, BLACK); d.setCursor(4, Y_HINT);
  d.print("<  >  page     esc exit");
}

static void pushChar(char c) {
  if (outlen >= (int)sizeof(outbuf) - 1) { memmove(outbuf, outbuf + 1, --outlen); }
  outbuf[outlen++] = c;
  drawDecoded();
}

// ----------------------------- audio -----------------------------
static void sideTone(bool on) {
  if (on && sidetone) M5Cardputer.Speaker.tone(toneHz);
  else                M5Cardputer.Speaker.stop();
}

// WinKeyer engine hooks: byte -> host CDC, keyed output -> local sidetone + dot.
static void wkTx  (void*, uint8_t b)   { Serial.write(b); }
static void wkKey (void*, bool down)   { sideTone(down); drawKeyDot(down); }
static void wkTone(void*, uint16_t hz) { toneHz = hz; }

// --------------------------- USB output --------------------------
static void emitRaw(bool down) {
  switch (outMode) {
    case OUT_HID:    if (down) Keyboard.press(HID_KEYCODE); else Keyboard.release(HID_KEYCODE); break;
    case OUT_SERIAL: Serial.write(down ? '1' : '0'); break;  // SK_ASCII; SK_LINE falls back (see header)
    default:         break;                                  // OUT_OFF: display/sidetone only
  }
}

static void sendChar(char c) {           // decoded text to host (decode / WinKeyer)
  switch (outMode) {
    case OUT_HID:      Keyboard.print(c);         break;
    case OUT_SERIAL:   Serial.print(c);           break;
    case OUT_WINKEYER: wk.report_paddle_char(c);  break;  // echo as WK paddle text
    default:           break;                             // OUT_OFF
  }
}

// output-key transition: drives sidetone, LED dot, and raw USB keying
static void markOutput(bool on) {
  keyDown = on;
  if (on) downStartUs = micros(); else upStartUs = micros();
  sideTone(on);
  drawKeyDot(on);
  if (!decode) emitRaw(on);
}

// feed a known element into the live display + decoder
static void feedElement(char e) {
  if (symLen < (int)sizeof(sym) - 1) sym[symLen++] = e;
  letterPending = true; wordPending = true;
  drawElements();
}

static void resetKeying() {
  if (keyDown) markOutput(false);
  kPhase = KP_IDLE; ditMem = dahMem = false;
  symLen = 0; letterPending = false; wordPending = false;
}

// --------------------------- keyer core --------------------------
static void startElement(char e, uint32_t du) {
  kElem  = e;
  kLenUs = (e == '.') ? du : 3 * du;
  kPhase = KP_MARK;
  markOutput(true);
  feedElement(e);
}

static void straightUpdate(uint32_t now) {
  bool pressed = (digitalRead(DIT_PIN) == LOW);
  if (pressed != keyDown && (now - lastEdgeUs) > DEBOUNCE_US) {
    lastEdgeUs = now;
    if (pressed) {
      markOutput(true);
    } else {
      float markMs = (micros() - downStartUs) / 1000.0f;
      markOutput(false);
      bool dah = markMs > (ditMs * 2.0f);
      if (!dah && markMs > 5.0f) ditMs = ditMs * 0.7f + markMs * 0.3f;  // adapt from dits
      feedElement(dah ? '-' : '.');
    }
  }
}

static void paddleUpdate(uint32_t now) {
  bool dit = (digitalRead(DIT_PIN) == LOW);
  bool dah = (digitalRead(DAH_PIN) == LOW);
  uint32_t du = (uint32_t)(ditMs * 1000.0f);
  bool iambic = (keyerMode == K_IAMBIC_A || keyerMode == K_IAMBIC_B);

  // iambic squeeze memory: A samples during the mark only; B also during the space
  if (iambic && kPhase != KP_IDLE) {
    bool window = (kPhase == KP_MARK) || (keyerMode == K_IAMBIC_B && kPhase == KP_SPACE);
    if (window) {
      if (kElem == '.' && dah) dahMem = true;
      if (kElem == '-' && dit) ditMem = true;
    }
  }

  switch (kPhase) {
    case KP_IDLE: {
      char e = dit ? '.' : (dah ? '-' : 0);
      if (e) startElement(e, du);
      break;
    }
    case KP_MARK:
      if (now - downStartUs >= kLenUs) { markOutput(false); kPhase = KP_SPACE; }
      break;
    case KP_SPACE:
      if (now - upStartUs >= du) {
        char next = 0;
        if (iambic) {
          if (kElem == '.')      next = (dah || dahMem) ? '-' : (dit ? '.' : 0);
          else                   next = (dit || ditMem) ? '.' : (dah ? '-' : 0);
          ditMem = dahMem = false;
        } else {                 // non-iambic paddle: hold a lever to repeat it
          if      (kElem == '.' && dit) next = '.';
          else if (kElem == '-' && dah) next = '-';
          else if (dit)                 next = '.';
          else if (dah)                 next = '-';
        }
        if (next) startElement(next, du);
        else      kPhase = KP_IDLE;
      }
      break;
  }
}

// letter / word finalization (shared by all modes)
static void gapUpdate() {
  if (keyDown) return;
  float gapMs = (micros() - upStartUs) / 1000.0f;
  if (letterPending && symLen > 0 && gapMs > ditMs * 2.0f) {   // ~letter gap
    sym[symLen] = 0;
    char ch = decodeMorse(sym);
    pushChar(ch);
    if (decode || outMode == OUT_WINKEYER) sendChar(ch);
    symLen = 0;
    letterPending = false;
    drawElements();
  }
  if (wordPending && !letterPending && gapMs > ditMs * 5.0f) { // ~word gap
    pushChar(' ');
    if (decode || outMode == OUT_WINKEYER) sendChar(' ');
    wordPending = false;
  }
}

// ----------------------------- setup -----------------------------
void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg);
  M5Cardputer.Display.setRotation(SCREEN_ROTATION);

  prefs.begin("cwkeyer", false);   // RW NVS; restores mode/WPM/tone/USB
  loadSettings();

  M5Cardputer.Speaker.setVolume(spkVol);

  pinMode(DIT_PIN, INPUT_PULLUP);
  pinMode(DAH_PIN, INPUT_PULLUP);
  ditMs = 1200.0f / wpm;

  Keyboard.begin();
  Serial.begin(115200);
  // A host opening the CDC port toggles DTR/RTS, which the S3's USB stack treats
  // as the auto-programming reset (reboot into the bootloader -> re-enumerate).
  // WinKeyer hosts and serial terminals do this on Open, so disable it.
  Serial.enableReboot(false);
  USB.begin();
  Serial.println("CW-USB ready");

  // WinKeyer host-mode engine: byte I/O over the CDC, keyed output to sidetone.
  static winkeyer::Host wkHost;
  wkHost.tx = wkTx; wkHost.key = wkKey; wkHost.tone = wkTone; wkHost.ctx = nullptr;
  wk.begin(wkHost);

  drawScreen();
}

void loop() {
  M5Cardputer.update();

  // ---- on-device controls ----
  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    for (auto c : M5Cardputer.Keyboard.keysState().word) {
      if (showHelp) {                        // help is a modal, paged overlay
        if      (c == ',')             { if (helpPage > 0)                { helpPage--; drawHelp(); } }
        else if (c == '/')             { if (helpPage < NUM_HELP_PAGES-1) { helpPage++; drawHelp(); } }
        else if (c == '`' || c == 'h') { showHelp = false; drawScreen(); }
        continue;
      }
      if      (c == 'u') { resetKeying(); outMode = (OutMode)((outMode + 1) % 4);
                           if (outMode == OUT_WINKEYER) while (Serial.available() > 0) Serial.read(); // drop stale RX
                           saveSettings(); drawScreen(); }
      else if (c == 'r') { resetKeying(); decode = !decode; saveSettings(); drawScreen(); }
      else if (c == 'k') { resetKeying(); keyerMode = (KeyerMode)((keyerMode + 1) & 3); saveSettings(); drawScreen(); }
      else if (c == 's') { sidetone = !sidetone; if (!sidetone) M5Cardputer.Speaker.stop(); saveSettings(); drawScreen(); }
      else if (c == '[') { if (wpm > 5)  { wpm--; ditMs = 1200.0f / wpm; saveSettings(); drawScreen(); } }
      else if (c == ']') { if (wpm < 40) { wpm++; ditMs = 1200.0f / wpm; saveSettings(); drawScreen(); } }
      else if (c == '-') { toneHz -= 50; if (toneHz < 200)  toneHz = 200;
                           if (keyDown && sidetone) M5Cardputer.Speaker.tone(toneHz); saveSettings(); drawScreen(); }
      else if (c == '=') { toneHz += 50; if (toneHz > 1200) toneHz = 1200;
                           if (keyDown && sidetone) M5Cardputer.Speaker.tone(toneHz); saveSettings(); drawScreen(); }
      else if (c == ',') { spkVol = (spkVol >= 16) ? spkVol - 16 : 0;   M5Cardputer.Speaker.setVolume(spkVol);
                           if (keyDown && sidetone) M5Cardputer.Speaker.tone(toneHz); saveSettings(); drawScreen(); }
      else if (c == '.') { spkVol = (spkVol <= 239) ? spkVol + 16 : 255; M5Cardputer.Speaker.setVolume(spkVol);
                           if (keyDown && sidetone) M5Cardputer.Speaker.tone(toneHz); saveSettings(); drawScreen(); }
      else if (c == 'y') { serKey = (serKey == SK_ASCII) ? SK_LINE : SK_ASCII; saveSettings(); drawScreen(); }
      else if (c == 'h') { showHelp = true; helpPage = 0; resetKeying(); drawHelp(); }
    }
  }

  if (showHelp) return;    // pause the keyer while the help overlay is up

  // WinKeyer host-mode: drain CDC RX into the engine and advance its sender.
  if (outMode == OUT_WINKEYER) {
    bool rx = false;
    while (Serial.available() > 0) { wk.feed((uint8_t)Serial.read()); rx = true; }
    wk.tick(millis());
    if (rx) Serial.flush();   // push the reply (version/echo/status) out now
  }

  uint32_t now = micros();
  if (keyerMode == K_STRAIGHT) straightUpdate(now);
  else                         paddleUpdate(now);
  gapUpdate();
}
