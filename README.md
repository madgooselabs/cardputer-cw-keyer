# esp32_morse — CW key → USB interface for the Cardputer-Adv

Turns an M5Stack **Cardputer-Adv** (ESP32-S3) into a USB interface for a Morse
key. It enumerates on the host PC as a **composite device** — a HID keyboard
*and* a CDC serial port, at the same time — and lets you pick which one the key
drives, with an optional on-device decoder.

## Hardware

Wire the key/paddle to the top-edge **Grove HY2.0-4P** port. Think of it as a
3.5 mm TRS jack:

| Grove wire | Signal | Paddle | Straight key |
|------------|--------|--------|--------------|
| Yellow     | G2     | **dit** (tip)  | **key contact** |
| White      | G1     | **dah** (ring) | unused |
| Black      | GND    | common (sleeve) | common |
| Red        | 5V     | not used | not used |

Dry contacts only — each pin runs `INPUT_PULLUP`, so a closed contact reads LOW.
No external voltage (3.3 V logic). A straight key uses just **G2 + GND**. Swap
`DIT_PIN` / `DAH_PIN` in `src/main.cpp` if your paddle is wired the other way.

## Build & flash (PlatformIO)

```
pio run -e cardputer-adv -t upload
```

The one non-obvious setting is in `platformio.ini`:
`-DARDUINO_USB_MODE=0` selects the **TinyUSB/OTG** stack. M5's stock snippets
ship `=1` (hardware Serial/JTAG), which **cannot** enumerate HID — leave it at 0.

**Reflashing:** once it's running as a pure TinyUSB device, auto-reset into the
bootloader may not fire. If upload fails, enter download mode by hand — set the
side switch OFF, hold **G0 (BOOT)** while powering on, release.

If the keyboard doesn't respond or M5Cardputer wants a newer core, switch to the
`pioarduino` platform line noted at the bottom of `platformio.ini` (gets you
arduino-esp32 3.x, which matches M5's "board manager ≥ 3.2.2" for the ADV's
TCA8418 keyboard).

## On-device controls

| Key | Action |
|-----|--------|
| `m` | output: **HID keyboard ↔ Serial (CDC)** |
| `d` | send: **raw keying ↔ decoded text** |
| `k` | keyer: **straight → paddle → iambic-A → iambic-B** |
| `s` | sidetone on / off |
| `[` / `]` | WPM down / up |

### Keyer modes

| Mode | Behavior |
|------|----------|
| **straight** | Single contact on G2. You form every dit, dah, and space by hand; the decoder classifies them by timing (adaptive, so your fist needn't be perfect). |
| **paddle** | Non-iambic. Each lever auto-repeats its own element at the set WPM while held. No squeeze behavior — good for single-lever paddles. |
| **iambic-A** | Squeeze both levers → alternating dits/dahs. Completes the element in progress when you release; no extra element. |
| **iambic-B** | Like A, but adds one extra alternate element after you release a squeeze (Curtis-B behavior). |

In the keyer modes, element timing is generated exactly from WPM, so what the
decoder shows is precise. `straight` is the only mode that adapts to your timing.
The A/B implementation is pragmatic (squeeze-memory sampling window), not a
cycle-exact Curtis replica — tune to taste against your paddle.

## Feedback (independent of the USB side)

The Cardputer gives you live feedback no matter which output/format is selected:

- **Sidetone** on the speaker while the key is down (`SIDETONE_HZ`, default 700 Hz;
  volume `SPK_VOLUME`). Toggle with `s`.
- **Display** (landscape): two status lines (out/send/tone, keyer/WPM), a red dot
  while keyed, a large **yellow line showing the dits and dahs** of the letter as
  you send it, and a large **cyan line of decoded letters**. The decoder runs for
  the display even in raw mode, so you always see what you're sending — only what
  goes *over USB* changes with `d`. Font size is `CONTENT_TXT` (default 4); drop
  it to 3 if you want more decoded history on screen. Rotation is `SCREEN_ROTATION`
  (1 = landscape; use 3 if it reads upside-down).

## What each mode sends to the host

- **HID + raw** — key-down presses `HID_KEYCODE` (spacebar by default),
  key-up releases it. Drives anything that listens for a key (online trainers,
  decoders). Change `HID_KEYCODE` to `KEY_LEFT_CTRL` if your app expects that.
- **HID + decoded** — types the decoded letters as if from a keyboard.
- **Serial + raw** — emits `'1'` on key-down, `'0'` on key-up over the CDC port.
  Dead simple to parse; open the COM port at 115200.
- **Serial + decoded** — prints decoded ASCII over the CDC port.

## Decoder notes

In **straight** mode the decoder is adaptive: `ditMs` seeds from WPM and then
tracks your dits, so your fist doesn't have to be metronomic. Dit/dah split at 2
units, letter gap at ~2 units, word gap at ~5. In the **keyer** modes timing is
generated from WPM and the element fed to the decoder is already known, so the
decode is exact. Unknown patterns print `*`.

## Layout

```
platformio.ini     build config (USB mode, platform, deps)
src/main.cpp       firmware
```
