# cardputer-cw-keyer — CW key → USB interface for the Cardputer-Adv

Turns an M5Stack Cardputer-Adv (ESP32-S3) into a USB interface for a Morse key.
It enumerates on the host PC as a composite device — a HID keyboard and a CDC
serial port at the same time — and lets you pick which one the key drives, with
an optional on-device decoder.

<table>
<tr>
<td align="center"><img src="docs/screen-main.png" width="360" alt="Main screen: keyer mode, WPM, key-down dot, live dits/dahs, decoded text"><br><sub>Main — live keying &amp; decode</sub></td>
<td align="center"><img src="docs/screen-help.png" width="360" alt="Paged help screen with the key legend"><br><sub>Help (<code>h</code>) — paged key legend</sub></td>
</tr>
</table>

## Hardware

Wire the key/paddle to the top-edge Grove HY2.0-4P port (think of it as a 3.5 mm
TRS jack):

| Grove wire | Signal | Paddle | Straight key |
|------------|--------|--------|--------------|
| Yellow | G2 | dit (tip) | key contact |
| White | G1 | dah (ring) | unused |
| Black | GND | common (sleeve) | common |
| Red | 5V | unused | unused |

Dry contacts only — each pin runs `INPUT_PULLUP`, so a closed contact reads LOW.
No external voltage (3.3 V logic). A straight key uses just G2 + GND. Swap
`DIT_PIN` / `DAH_PIN` in `src/main.cpp` if your paddle is wired the other way.

## Build & flash (PlatformIO)

```
pio run -e cardputer-adv -t upload
```

The one non-obvious setting is in `platformio.ini`: `-DARDUINO_USB_MODE=0`
selects the TinyUSB/OTG stack. M5's stock snippets ship `=1` (hardware
Serial/JTAG), which cannot enumerate HID — leave it at 0.

Reflashing: once it's running as a pure TinyUSB device, auto-reset into the
bootloader may not fire. If upload fails, enter download mode by hand — set the
side switch OFF, hold G0 (BOOT) while powering on, release.

If the keyboard doesn't respond or M5Cardputer wants a newer core, switch to the
`pioarduino` platform line at the bottom of `platformio.ini` (arduino-esp32 3.x,
which matches M5's "board manager ≥ 3.2.2" for the ADV's TCA8418 keyboard).

## On-device controls

| Key | Action |
|-----|--------|
| `u` | output: HID keyboard → Serial (CDC) → off → WinKeyer |
| `r` | send: raw keying ↔ decoded text |
| `k` | keyer: straight → paddle → iambic-A → iambic-B |
| `s` | sidetone on / off |
| `[` / `]` | WPM down / up |
| `-` / `=` | sidetone pitch down / up (50 Hz steps, 200–1200) |
| `,` / `.` | sidetone volume down / up (steps of 16, 0–255) |
| `y` | serial raw signalling: `1`/`0` bytes ↔ line (see note) |
| `h` | help screen — paged (`,` / `/` page left / right, `Esc` exits) |

All settings (keyer, WPM, output, tone pitch/volume/mute, serial signalling)
persist across reboots in NVS (`Preferences`, namespace `cwkeyer`).

### Keyer modes

| Mode | Behavior |
|------|----------|
| straight | Single contact on G2. You form every dit, dah, and space by hand; the decoder classifies them by timing (adaptive, so your fist needn't be perfect). |
| paddle | Non-iambic. Each lever auto-repeats its own element at the set WPM while held. No squeeze behavior — good for single-lever paddles. |
| iambic-A | Squeeze both levers → alternating dits/dahs. Completes the element in progress when you release; no extra element. |
| iambic-B | Like A, but adds one extra alternate element after you release a squeeze (Curtis-B behavior). |

In the keyer modes, element timing is generated exactly from WPM, so the decode
is precise. `straight` is the only mode that adapts to your timing. The A/B
implementation is pragmatic (squeeze-memory sampling window), not a cycle-exact
Curtis replica — tune to taste against your paddle.

## Feedback (independent of the USB side)

Live feedback no matter which output/format is selected:

- Sidetone on the speaker while the key is down (default 700 Hz). Pitch live on
  `-`/`=` (200–1200 Hz), volume on `,`/`.` (0–255), mute on `s`; all persist.
  The small cyan line under the status rows shows `tone <Hz> v<vol>`.
- Display: keyer mode + WPM and a red key-down dot up top, a dim tone/USB status
  line, a large amber line of the dits/dahs as you send them, and a large cyan
  line of decoded letters. The decoder runs the display even in raw mode, so you
  always see what you're sending — only what goes over USB changes with `r`.
  Font size is `CONTENT_TXT` (default 4); `SCREEN_ROTATION` is 1 (landscape; use
  3 if it reads upside-down).

## What each mode sends to the host

- HID + raw — key-down presses `HID_KEYCODE` (spacebar by default), key-up
  releases it. Drives anything that listens for a key (online trainers,
  decoders). Change `HID_KEYCODE` to `KEY_LEFT_CTRL` if your app expects that.
- HID + decoded — types the decoded letters as if from a keyboard.
- Serial + raw — signalling selectable with `y`:
  - `1`/`0` bytes (default) — emits `'1'` on key-down, `'0'` on key-up over the
    CDC port. Simple to parse; open the COM port at 115200.
  - line — a device-asserted modem line (RTS/DCD) isn't available: the ESP32-S3
    Arduino USB-CDC API exposes no device→host line control, and the host's
    DTR/RTS pins drive the S3's reset/boot. This option falls back to the `1`/`0`
    bytes; true line keying would need a custom TinyUSB CDC build.
- Serial + decoded — prints decoded ASCII over the CDC port.
- off — a stop in the `u` cycle that sends nothing over USB; the display and
  sidetone still work (local practice without touching the host).
- WinKeyer — presents to the host as a K1EL WinKeyer (reports v3.1), so CW
  logging/contest software (N1MM, fldigi, K1EL's own WK3demo) drives it over the
  CDC port: text the host sends is keyed as CW on the sidetone, and characters
  you send on the paddle are echoed back to the host. Status shows `USB WK`.
  **Keys the sidetone only today — see To-do.**

## Decoder notes

In straight mode the decoder is adaptive: `ditMs` seeds from WPM and then tracks
your dits, so your fist doesn't have to be metronomic. Dit/dah split at 2 units,
letter gap at ~2 units, word gap at ~5. In the keyer modes timing is generated
from WPM and the element fed to the decoder is already known, so the decode is
exact. Unknown patterns print `*`.

## To-do

- **Rig keying.** WinKeyer mode (and the keyer in general) drives the sidetone
  but has no output to a transmitter's key line, so it can't put CW on the air
  yet. An opto-isolated key output (a GPIO → opto → the rig's KEY jack) would
  make it a real on-air keyer and light up the WinKeyer PTT/tune commands, which
  are parsed but idle until then. Left for later — contributions welcome.

## Layout

```
platformio.ini     build config (USB mode, platform, deps)
src/main.cpp       firmware
docs/              README screen renders
```
