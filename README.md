# Beetle Guardian for ESP32

An offline pet for the **Waveshare ESP32-S3-Touch-AMOLED-1.8 V2**. Beetle Guardian Combo idles on a dark red background. Tap to play jump, wave, run right, run left, waiting, working, review, and failed animations in order. Hold and drag to make the beetle look toward your finger. Release to return to idle. After about 60 seconds without a tap, the display goes black and animation pauses. Press and release the side PWR button to wake the pet. Hold PWR until the screen blanks and the mic mutes. The board stays powered while the screen is off. A short press and release of BOOT also wakes the screen while the board is running. Release BOOT before resetting or powering on the board so it boots normally.

## Build and try it

Use ESP-IDF 5.5 in an activated ESP-IDF terminal. The build resolves Waveshare BSP 2.0.3 for the V2 AMOLED and touch hardware.

```powershell
idf.py set-target esp32s3
idf.py build
```

On a new board, verify display and touch with the [Waveshare BSP quickstart](https://docs.waveshare.com/ESP32-S3-Touch-AMOLED-1.8/ESP-IDF) first. Identify the matching USB serial port and preserve any existing firmware you need before flashing.

```powershell
idf.py -p COMx flash monitor
```

Check for `Pet UI ready` in the log. Confirm that eight taps cycle through the action animations, then hold and drag around the beetle to check the looking poses. Confirm that the display goes black after inactivity and a short PWR press wakes it.

## Source and graphics

- `main/pet.c` implements the pet interaction in LVGL.
- `assets/beetle.webp` is the Beetle Guardian Combo sprite sheet exported from ChatGPT Pets.
- `main/beetle.rgb565` contains 73 frames covering all nine animations and 16 directional poses. The 192 × 208 source frames are individually compressed to fit the existing app partition and displayed at 216 × 234. The packer also generates the frame timing and offsets in `main/beetle_frames.h`. To regenerate it, install Pillow 12.1 or newer in Python and run `python tools/pack_sprites.py` from the project root.

This prototype runs a local behavior loop. Conversation and model connectivity are future features.



## Microphone check

Tap the light blue microphone button to start or stop capture. A slash across the icon indicates the microphone is muted. The beetle turns its head while the microphone is active. Speak near the board and watch for the small level bar to move. Tapping the button again stops capture, and the board also mutes when the display blanks. The firmware starts muted and discards the samples after measuring their level. It does not stream audio or play voice replies in this build.




## Battery

The top-left battery icon shows the measured charge percentage when a battery is connected. On USB power with no battery it shows **USB**. An unavailable reading appears as **--%**.

## iPhone Wi-Fi setup

1. Wake the display with PWR or BOOT if needed, then tap **Settings** in the top-right corner.
2. Use the iPhone Camera to scan **1. Join Wi-Fi**. Join **Beetle Setup**, even if iOS reports that it has no Internet.
3. Once the iPhone joins, the beetle switches to the setup-page QR code. Scan it or open `http://192.168.4.1/` in Safari.
4. Pick a scanned 2.4 GHz network or choose **Other / hidden network**. Enter its password and tap **Connect and save Wi-Fi**. Leave the password blank to reuse a saved password for that same network. Up to eight networks are remembered. A failed connection keeps the previous settings.
5. Tap **Done** on the beetle to close the temporary setup network. It also closes after five minutes.

If taps land off target, tap **Calibrate touch** in Settings and then tap the center of each of the three dots. A consistent offset is saved across reboots.

The separate **OpenAI API key** form replaces the key only when you enter a new key and tap **Save API key**. Wi-Fi changes leave the key alone. Saving a key does not join or change a Wi-Fi network. The key is stored in the device's local flash, which is currently unencrypted. This build provisions settings and joins Wi-Fi. It does not yet open a GPT-Live session.


## USB setup from Windows

Connect the beetle with a USB data cable and close other serial monitors. From this project folder in an activated ESP-IDF PowerShell, run:

```powershell
python tools/serve_usb_setup.py
```

Open `http://127.0.0.1:8765/` in desktop Chrome or Edge. Select **Connect over USB** and choose the Espressif USB Serial/JTAG port (COM4 on the development computer). The page talks to the device directly over Web Serial. The local server only serves the page. Leave the beetle on its home screen; phone setup is optional. Wi-Fi and API key changes use the same independent settings as iPhone setup.
