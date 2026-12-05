# Beetle Guardian for ESP32

An offline pet for the **Waveshare ESP32-S3-Touch-AMOLED-1.8 V2**. Beetle Guardian Combo idles on a dark red background. Tap to play jump, wave, run right, run left, waiting, working, review, and failed animations in order. Hold and drag to make the beetle look toward your finger. Release to return to idle. After about 60 seconds without a tap, the display goes black and animation pauses. Press and release the side BOOT button to wake the pet. Hold BOOT for about one second to blank the screen and mute the mic. The board stays powered while the screen is off. Release BOOT before resetting or powering on the board.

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

Check for `Pet UI ready` in the log. Confirm that eight taps cycle through the action animations, then hold and drag around the beetle to check the looking poses. Confirm that the display goes black after inactivity and a short BOOT press wakes it.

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

1. Wake the display with BOOT if needed, then tap **Settings** in the top-right corner.
2. Use the iPhone Camera to scan **1. Join Wi-Fi**. Join **Beetle Setup**, even if iOS reports that it has no Internet.
3. Scan **2. Open setup** or open `http://192.168.4.1/` in Safari.
4. Enter the name and password of a 2.4 GHz network. Tap **Connect and save** and wait for **Connected and saved**. The candidate network must acquire an IP address before it is saved.
5. Tap **Done** on the beetle to close the temporary setup network. It also closes after five minutes.

The form has an optional OpenAI API key field for the planned direct GPT-Live connection. Enter a key only on the local setup page. Leaving it empty keeps the saved key. The key is stored in the device's local flash, which is currently unencrypted. This build provisions settings and joins Wi-Fi. It does not yet open a GPT-Live session.
