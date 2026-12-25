# Claude Buddy for ESP32-C6-GEEK

A USB stick that shows what Claude is doing on your computer and lets you
answer its permission requests with one button. It is a port of Anthropic's
[claude-desktop-buddy](https://github.com/anthropics/claude-desktop-buddy)
example to the Waveshare ESP32-C6-GEEK.

[Русская версия](README.ru.md)

| Request | At work |
| --- | --- |
| ![A permission request](docs/04_prompt.png) | ![Recent activity](docs/03_working.png) |

Unofficial community project, not made or endorsed by Anthropic or Waveshare.

## What you need

- Waveshare ESP32-C6-GEEK. The screen is wired the same on V1 and V2.
- A computer with Bluetooth and the Claude desktop app. Tested on Windows 11.

## Install

**From the browser:** open the [install page](https://belomaxorka.github.io/claude-buddy-geek/) in Chrome or Edge, plug in
the board and press the button.

**From the command line:**

1. Download `claude-buddy-geek-<version>.bin` from [Releases](https://github.com/belomaxorka/claude-buddy-geek/releases/latest).
2. Flash it at offset `0x0`:

   ```
   pip install esptool
   esptool --chip esp32c6 write-flash 0x0 claude-buddy-geek-<version>.bin
   ```

If you erased the board, it comes back with a new `Claude-XXXX` name: choose
**Forget** in the Claude app and connect to the new one. The old entry in the
Windows Bluetooth settings can be removed.

If the board does not connect, unplug it, hold BOOT and plug it in again.
This image resets settings and pairing. To update without losing them, flash
only `firmware.bin` at `0x10000`.

## Pair with Claude

1. In the Claude app: **Help → Troubleshooting → Enable Developer Mode**.
2. **Developer → Open Hardware Buddy… → Connect**, then pick `Claude-XXXX`.
3. Type the 6-digit code from the stick's screen.

## The BOOT button

| Where | Tap | Hold |
| --- | --- | --- |
| Permission request | allow once | deny |
| Any screen | next screen | menu |
| Menu | next item | select |

The menu has brightness, rotation, 18 pets, a demo mode and reset options.

## Which requests reach the stick

The Claude app decides this, not the firmware. It sends a request only if the
stick can show all of it: up to 42 plain ASCII characters and no extra
arguments. `git push` or `mkdir test` can be answered with the button. Creating
or editing files, long commands and Cyrillic text cannot: the stick then shows
"Answer on the PC". In auto mode Claude rarely asks at all.

## Safety

- Data flows only over an encrypted link paired with the code on the screen.
- A press that began before a request appeared, or while it changed, is ignored.
- If a command does not fit on the screen, the stick says so. Read it on the
  computer before you allow it.
- "Allow" is always for one time only.

## Differences from the original

- One button instead of two, landscape and portrait layouts, Cyrillic text.
- Bluetooth is written directly on NimBLE for the ESP32-C6.
- Shake, face-down nap and sound are gone: the board has no such hardware.

## Build

You need [arduino-cli](https://arduino.github.io/arduino-cli/) and the exact
versions listed in [build.yml](.github/workflows/build.yml).

```
arduino-cli compile -b esp32:esp32:esp32c6:CDCOnBoot=cdc,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB firmware
```

### Tests on the board

Add `--build-property "compiler.cpp.extra_flags=-DBUDDY_TEST"` to get a test
build that takes commands over USB. Never use it day to day: any program on the
computer could press its button.

```
pip install pyserial bleak
python tools/device_test.py COM5 shots   # screens, button, prompts
python tools/ble_check.py COM5           # pairing and answers (Windows)
```

## License

MIT, see [LICENSE](LICENSE). The original firmware is © Anthropic, PBC. The
"bufo" GIFs from the original repository are third-party art and not included.
