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
 * On-device controls (Cardputer keyboard):
 *   m        output : HID keyboard  <->  Serial (CDC)
 *   d        send   : RAW keying     <->  decoded text
 *   k        keyer  : straight -> paddle -> iambic-A -> iambic-B
 *   s        sidetone on / off
 *   [  /  ]  WPM down / up
 */

#include <M5Cardputer.h>
#include <USB.h>
#include <USBHIDKeyboard.h>
#include <string.h>

// ------------------------- user config -------------------------
static const int      DIT_PIN     = 2;     // Grove G2 (Yellow) -- dit paddle / straight key
static const int      DAH_PIN     = 1;     // Grove G1 (White)  -- dah paddle
static const uint8_t  HID_KEYCODE = ' ';   // HID raw-keying output. KEY_LEFT_CTRL also common.
static const uint32_t DEBOUNCE_US = 1500;  // straight-key contact debounce
static const int      SIDETONE_HZ = 700;   // speaker sidetone pitch
static const uint8_t  SPK_VOLUME  = 160;   // 0-255
static int            wpm         = 15;     // 1 dit = 1200/wpm ms
// ---------------------------------------------------------------

USBHIDKeyboard Keyboard;

enum OutMode  { OUT_HID, OUT_SERIAL };
enum KeyerMode { K_STRAIGHT, K_PADDLE, K_IAMBIC_A, K_IAMBIC_B };

static OutMode   outMode   = OUT_HID;
static KeyerMode keyerMode = K_STRAIGHT;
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
static const int STATUS_TXT  = 2;     // status/header text size
static const int CONTENT_TXT = 4;     // live-element & decoded text size (was 2)
static const int Y_STAT1 = 2;
static const int Y_STAT2 = 20;
static const int Y_ELEM  = 48;
static const int Y_DEC   = 86;
static const int Y_HINT  = 120;
static const int ROW_H   = 8 * CONTENT_TXT + 2;   // clear height for a content row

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

// ----------------------------- display -----------------------------
static void drawKeyDot(bool on) {
  M5Cardputer.Display.fillRect(216, 2, 20, 16, on ? RED : BLACK);
}

static void drawElements() {
  auto &d = M5Cardputer.Display;
  d.fillRect(0, Y_ELEM, 240, ROW_H, BLACK);
  d.setTextSize(CONTENT_TXT); d.setTextColor(YELLOW, BLACK); d.setCursor(4, Y_ELEM);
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
  d.setTextSize(STATUS_TXT);
  d.setTextColor(GREEN, BLACK);  d.setCursor(4, Y_STAT1);
  d.printf("%s %s t:%s", outMode == OUT_HID ? "HID" : "SER", decode ? "dec" : "raw", sidetone ? "on" : "off");
  d.setTextColor(WHITE, BLACK);  d.setCursor(4, Y_STAT2);
  d.printf("%s %dwpm", keyerName(), wpm);
  d.setTextSize(1);
  d.setTextColor(DARKGREY, BLACK); d.setCursor(4, Y_HINT);
  d.print("m d s k:mode   [ ]:wpm");
  drawElements();
  drawDecoded();
  drawKeyDot(keyDown);
}

static void pushChar(char c) {
  if (outlen >= (int)sizeof(outbuf) - 1) { memmove(outbuf, outbuf + 1, --outlen); }
  outbuf[outlen++] = c;
  drawDecoded();
}

// ----------------------------- audio -----------------------------
static void sideTone(bool on) {
  if (on && sidetone) M5Cardputer.Speaker.tone(SIDETONE_HZ);
  else                M5Cardputer.Speaker.stop();
}

// --------------------------- USB output --------------------------
static void emitRaw(bool down) {
  if (outMode == OUT_HID) { if (down) Keyboard.press(HID_KEYCODE); else Keyboard.release(HID_KEYCODE); }
  else                    { Serial.write(down ? '1' : '0'); }
}

static void sendChar(char c) {           // decoded text to host (decode mode only)
  if (outMode == OUT_HID) Keyboard.print(c);
  else                    Serial.print(c);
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
    if (decode) sendChar(ch);
    symLen = 0;
    letterPending = false;
    drawElements();
  }
  if (wordPending && !letterPending && gapMs > ditMs * 5.0f) { // ~word gap
    pushChar(' ');
    if (decode) sendChar(' ');
    wordPending = false;
  }
}

// ----------------------------- setup -----------------------------
void setup() {
  auto cfg = M5.config();
  M5Cardputer.begin(cfg);
  M5Cardputer.Display.setRotation(SCREEN_ROTATION);
  M5Cardputer.Speaker.setVolume(SPK_VOLUME);

  pinMode(DIT_PIN, INPUT_PULLUP);
  pinMode(DAH_PIN, INPUT_PULLUP);
  ditMs = 1200.0f / wpm;

  Keyboard.begin();
  Serial.begin(115200);
  USB.begin();
  Serial.println("CW-USB ready");

  drawScreen();
}

void loop() {
  M5Cardputer.update();

  // ---- on-device controls ----
  if (M5Cardputer.Keyboard.isChange() && M5Cardputer.Keyboard.isPressed()) {
    for (auto c : M5Cardputer.Keyboard.keysState().word) {
      if      (c == 'm') { resetKeying(); outMode = (outMode == OUT_HID) ? OUT_SERIAL : OUT_HID; drawScreen(); }
      else if (c == 'd') { resetKeying(); decode = !decode; drawScreen(); }
      else if (c == 'k') { resetKeying(); keyerMode = (KeyerMode)((keyerMode + 1) & 3); drawScreen(); }
      else if (c == 's') { sidetone = !sidetone; if (!sidetone) M5Cardputer.Speaker.stop(); drawScreen(); }
      else if (c == '[') { if (wpm > 5)  { wpm--; ditMs = 1200.0f / wpm; drawScreen(); } }
      else if (c == ']') { if (wpm < 40) { wpm++; ditMs = 1200.0f / wpm; drawScreen(); } }
    }
  }

  uint32_t now = micros();
  if (keyerMode == K_STRAIGHT) straightUpdate(now);
  else                         paddleUpdate(now);
  gapUpdate();
}
