# STLink

![ST_Link: grow your Bose SoundTouch ecosystem. Any AUX speaker, PRESS & PLAY.](docs/social.png)

**A DIY Bose® SoundTouch® Wireless Link, made from two small boards.**

**KEEP YOUR SOUNDTOUCH ECOSYSTEM ALIVE · ADD ANY SPEAKER WITH AN AUX INPUT TO PRESS & PLAY**

STLink turns an ESP32-S3 and a PCM5102A DAC into a replica of the SoundTouch Wireless Link adapter. Plug it into any powered speaker, amplifier or stereo with an AUX input, and that speaker joins your SoundTouch system, at a fraction of the cost of the original adapter.

It is the companion of [S_TOUCH_PRO](https://github.com/morris-v/S_TOUCH_PRO), and it also works **on its own, without S_TOUCH_PRO, as a Spotify Connect speaker**.

[⚡ Web installer](https://morris-v.github.io/STLink/flash/) · [📦 Releases](../../releases) · [🔊 S_TOUCH_PRO](https://github.com/morris-v/S_TOUCH_PRO) · [📣 **Help us ask Spotify: reply here**](https://community.spotify.com/forum/en/discussion/7566101/rethinking-spotify-s-diy-indie-hardware-stance-esp32-support-soloist-s-limits-and-a-better-path)

*Unofficial project. Not affiliated with, endorsed by or supported by Bose Corporation or Spotify.*

<p align="center">
  <img src="docs/media/stlink-closed-caps.jpg" width="420" alt="STLink in its 3D-printed case, with six preset buttons and four control buttons">
</p>

## What it does

- **Acts like a real SoundTouch Wireless Link.** The Bose SoundTouch app and S_TOUCH_PRO see it as a Wireless Link adapter: same API on port 8090, same sources, native presets.
- **Physical buttons the original never had.** Presets 1-6 on the case, plus POWER, VOL+, VOL- and AUX. Press a preset and it plays. Hold a preset for 2 seconds to store what is playing. **The buttons need S_TOUCH_PRO** (it holds the presets and the accounts).
- **Multiroom.** It joins SoundTouch zones as master or slave, in sync with SoundTouch 10, 20 and 30 speakers and with other STLinks. As master it stays visible in the Bose app, and a slave that is switched off is told to leave the zone.
- **Spotify Connect.** Pick "STLink" in the Spotify app on your phone or computer and it plays. No S_TOUCH_PRO needed for this. On its own, STLink is **only a Spotify Connect speaker**: you control it from the Spotify app and the buttons do nothing. Works with any Spotify account (e-mail, Google, Apple or Facebook sign-in), jumps instantly when you move the time bar, and when a playlist or album ends it keeps going with similar music (autoplay, if it is on in your Spotify account).
- **Internet radio and presets** through S_TOUCH_PRO, which acts as the local SoundTouch cloud.
- **Status LED.** Green = Spotify, blue = radio, yellow = AUX (blinking while playing), red = no Wi-Fi, white flash = button press.

Tested with SoundTouch 10, 20 and 30, STLink ↔ STLink, and SoundTouch ↔ STLink zones in both directions.

## ⚠️ Spotify and DIY hardware: add your voice

> [!IMPORTANT]
> ### 📣 Please reply to our request to Spotify
>
> **👉 [REPLY HERE: Rethinking Spotify's DIY & Indie Hardware Stance](https://community.spotify.com/forum/en/discussion/7566101/rethinking-spotify-s-diy-indie-hardware-stance-esp32-support-soloist-s-limits-and-a-better-path) 👈**
>
> **Every reply counts.** If you use STLink, cspot or any DIY Spotify speaker, take one minute and post a reply there with your own case: **what you built, that you pay for Premium, and what you would need.** The more real users reply, the more likely Spotify is to pay attention.

> [!WARNING]
> **Why it matters.** Since late 2026 Spotify has been changing how it hands out audio keys. Unofficial clients (librespot and the projects built on it) are being refused, account by account, and there is no known fix. STLink plays Spotify through [cspot](https://github.com/feelfreelinux/cspot), so **Spotify Connect on STLink may stop working for your account at some point**. Internet radio, AUX, presets and multiroom are not affected, and neither are the Bose speakers themselves.
>
> Spotify's official option for small devices (Soloist) needs a full operating system, binaries that expire every 90 days and a 5-user limit, which rules out a $10 ESP32 board.

## See it in action

<table>
  <tr>
    <td align="center"><img src="docs/media/stpro-webapp-stlink.png" width="260" alt="S_TOUCH_PRO WebApp controlling STLink"><br><b>With S_TOUCH_PRO.</b> Presets, Spotify and volume from the WebApp.</td>
    <td align="center"><img src="docs/media/bose-app-stlink.png" width="380" alt="The Bose SoundTouch app showing STLink as a Wireless Link"><br><b>In the Bose app.</b> It shows up as a Wireless Link adapter.</td>
  </tr>
  <tr>
    <td align="center"><img src="docs/media/stlink-open-buttons.jpg" width="320" alt="Inside the case: the button boards"><br><b>Inside.</b> The two button boards under the lid.</td>
    <td align="center"><img src="docs/media/stlink-boards-inside.jpg" width="320" alt="ESP32-S3 and PCM5102A boards in the case"><br><b>Two boards.</b> ESP32-S3 on the left, PCM5102A DAC on the right.</td>
  </tr>
  <tr>
    <td align="center"><img src="docs/media/stlink-breadboard.jpg" width="320" alt="Breadboard prototype"><br><b>Prototype.</b> The first version on a breadboard.</td>
    <td align="center"><img src="docs/media/bose-app-spotify.png" width="320" alt="Spotify playing on STLink from the Bose app"><br><b>Spotify.</b> Now playing on STLink.</td>
  </tr>
</table>

## Hardware

| Part | Notes |
|---|---|
| ESP32-S3 **N16R8** board (16 MB flash, 8 MB PSRAM) | **It must be the N16R8.** Spotify, multiroom and the audio buffers need the 8 MB PSRAM and the 16 MB flash; boards with less memory (N4, N8, N8R2...) will not work. Tested with a NiceMCU ESP32-S3 N16R8. Buy: [AliExpress](https://www.aliexpress.com/w/wholesale-esp32-s3-n16r8.html) · [Amazon](https://www.amazon.com/s?k=esp32-s3+n16r8) |
| PCM5102A I2S DAC board | The common purple board with a 3.5 mm jack. Buy: [AliExpress](https://www.aliexpress.com/w/wholesale-pcm5102a.html) · [Amazon](https://www.amazon.com/s?k=pcm5102a+i2s+dac) |
| 6 push buttons (optional, need S_TOUCH_PRO) | Presets 1-6. A small 6-key tactile button board (about 56 x 15 mm) fits the case. |
| 4 push buttons (optional, need S_TOUCH_PRO) | POWER, VOL+, VOL-, AUX. A small 4-key tactile button board (about 33 x 13 mm) fits the case. |
| Small stick-on heatsink | An aluminium heatsink of about 9 x 9 mm on the ESP32-S3 module. Recommended: STLink streams all day inside a closed case. |
| USB-C 5 V supply | Any phone charger. |
| 3D-printed case (optional) | Two versions, with or without buttons: see [3D-printed case](#3d-printed-case). |

### Tested boards

STLink has been tested with a **NiceMCU ESP32-S3 N16R8** and a **PCM5102A** DAC, the two boards in the photo. Other ESP32-S3 N16R8 boards should work but have not been tested. Seeed Studio XIAO boards have not been tested.

<p align="center"><img src="docs/media/stlink-boards-inside.jpg" width="480" alt="The two tested boards inside the case: a NiceMCU ESP32-S3 N16R8 on the left and a PCM5102A DAC on the right"></p>

### Wiring

The buttons connect between the GPIO and GND (internal pull-up, active LOW).

| Function | ESP32-S3 GPIO |
|---|---|
| DAC **BCK** | 11 |
| DAC **DIN** | 9 |
| DAC **LCK** | 7 |
| DAC **VIN / GND** | 5 V (or 3.3 V) / GND |
| POWER | 21 |
| VOL+ | 17 (or 18) |
| VOL- | 15 (or 16) |
| AUX | 13 (or 14) |
| Preset 1 | 5 |
| Preset 2 | 2 |
| Preset 3 | 3 |
| Preset 4 | 41 |
| Preset 5 | 40 |
| Preset 6 | 38 |
| Status LED (on-board WS2812) | 48 |

VOL+, VOL- and AUX each listen on two GPIOs, so either one works.

**PCM5102A configuration pins (important):**

| PCM5102A pin | Connect to |
|---|---|
| **FMT** | GND |
| **FLT** | GND |
| **DEMP** | GND |
| **SCK** | GND |
| **XSMT** | 3V3 |

Many boards have small solder pads (H / L) for these on the back: L = GND, H = 3V3. Do not leave any of them floating: a floating FMT causes noise, and XSMT left low keeps the DAC muted. Solder the connections and keep the wires short: loose breadboard wires can cause crackling and short dropouts. Only BCK, LCK and DIN (plus power and GND) go to the ESP32.

## 3D-printed case

Two versions, both for the ESP32-S3 N16R8 + PCM5102A. Files in [`stl/`](stl/).

<table>
  <tr>
    <td align="center"><img src="docs/media/case-v11b-buttons.png" width="320" alt="Case V11b with holes for 10 buttons"><br><b>V11b, with buttons.</b> Presets 1-6 plus POWER, VOL+, VOL- and AUX, with the numbers on the lid. The buttons work with S_TOUCH_PRO.</td>
    <td align="center"><img src="docs/media/case-v7-no-buttons.png" width="320" alt="Case V7 without buttons"><br><b>V7, without buttons.</b> Control it from S_TOUCH_PRO, the Bose app or Spotify. The best choice if you will use STLink only as a Spotify Connect speaker.</td>
  </tr>
  <tr>
    <td align="center"><img src="docs/media/stlink-build-heatsink.jpg" width="320" alt="V7 case open: DAC on the left, ESP32-S3 with heatsink on the right, white light pipe in the lid"><br><b>Inside the V7.</b> DAC on the left, ESP32-S3 with its heatsink on the right, white light pipe for the LED in the lid.</td>
    <td align="center"><img src="docs/media/case-v11b-design.png" width="320" alt="Design view of the V11b lid with the button caps"><br><b>V11b design.</b> Button caps over the two button boards.</td>
  </tr>
</table>

| File | What it is |
|---|---|
| `STLink_case_V11b_buttons.stl` | Case **with buttons**: box and lid with the button holes and numbers. |
| `STLink_case_V11b_buttons_box_only.stl` | Only the box of the V11b, to reprint it without the lid. |
| `STLink_case_V7_no_buttons.stl` | Case **without buttons**: box and lid. |
| `STLink_case_V7_LED_light_pipe_white_PLA.stl` | Light pipe for the status LED. Print it in **white PLA** so the LED shines through the lid. |

PLA is fine. The side vents and the heatsink keep the ESP32-S3 cool.

## Install

### Option A: one-click web installer (easiest)

Open the **[STLink web installer](https://morris-v.github.io/STLink/flash/)** in Chrome or Edge on a computer, plug the ESP32-S3 in by USB and press **Connect & Install**. That's it: nothing to install, nothing to compile.

If the board is not detected, hold BOOT while plugging in the USB cable.

<details>
<summary>Prefer to flash the file yourself?</summary>

Download `STLink-<version>-factory.bin` from [Releases](../../releases) and write it **at address 0x0**:

```
esptool --chip esp32s3 write-flash 0x0 STLink-<version>-factory.bin
```

</details>
### Option B: update a running STLink over Wi-Fi

Open `http://stlink.local/update` (or `http://<STLink-IP>/update`) and upload `STLink-<version>-ota.bin` from Releases.

### Option C: build it yourself

The firmware is built with [PlatformIO](https://platformio.org/) using the pioarduino platform (Arduino core 3.3.12). See [`firmware/platformio.ini`](firmware/platformio.ini) for why the Arduino IDE is not used.

```
cd firmware
pio run
pio run -t upload
```

The first build takes about 30 minutes, because it recompiles the Arduino core libraries with a larger TCP window for smooth streaming.

## First setup

1. Power STLink. With no saved Wi-Fi, it opens a setup network called **Bose ST WLA** (steady blue LED).
2. Connect to it with your phone. The setup page opens (or go to `http://192.168.4.1`).
3. Choose your Wi-Fi, type the password, give it a name, and save.
4. STLink restarts and joins your network. Its local page is at `http://stlink.local`.

From there:

- **Without S_TOUCH_PRO:** open Spotify, tap the devices icon and pick STLink. That is all it does on its own: the buttons and presets need S_TOUCH_PRO.
- **With S_TOUCH_PRO:** STLink appears next to your SoundTouch speakers, with presets, radio, Spotify and multiroom.

## The local page: `http://stlink.local`

Open it from any phone or computer on your network (or use the STLink's IP). Everything on it, from top to bottom:

| Section | What it does |
|---|---|
| **Status box** | Live info, refreshed every few seconds: source (Spotify, radio, AUX or standby), what is playing, volume and active preset, the Spotify account in use, the S_TOUCH_PRO server it talks to, and memory and temperature. |
| **1 to 6** | Play presets 1-6, like the buttons on the case. Hover over a button to see the preset's name. |
| **⏻ · VOL- · VOL+ · ⏯** | Power on/off, volume down/up, play/pause. |
| **Multiroom sync** | Fine-tunes this STLink's timing in a zone, from -100 to +100 ms. If STLink sounds **later** than the other speakers, move it to **−**; if it sounds **earlier**, move it to **+**. **DEFAULT (0)** goes back to the factory timing. Below it: the zone it is in, the current sync error and how many times it resynced. Most setups need no change. |
| **Extra Spotify volume** | Adds 0 to +6 dB to Spotify only (default +3 dB), so Spotify and the radio play at a similar loudness. |
| **Name** | The name shown in the Bose app, S_TOUCH_PRO and Spotify. |
| **.local domain** | The address of this page: `stlink` gives `http://stlink.local`. Give each STLink its own (for example `kitchen`) if you have more than one. |
| **Physical buttons** | Turn off if your STLink has no buttons wired (V7 case), so floating pins cannot trigger anything. |
| **Beep on power-up** | The short beep when it starts. Turn it off for a bedroom, so a power cut at night does not wake anyone. |
| **SAVE** | Saves name, domain and the two switches. |
| **OTA firmware** | Opens `/update` to install a new `-ota.bin` over Wi-Fi. |
| **Erase Wi-Fi** | Forgets the Wi-Fi network and opens the **Bose ST WLA** setup network again (use it when you change router). Everything else is kept. |
| **Factory reset** | Erases **everything**: Wi-Fi, name, presets, Spotify account and zone. STLink starts as new. |

For troubleshooting, `http://stlink.local/log` shows the last 1000 log lines (`/log?n=100` for the last 100) and `http://stlink.local/status.json` gives the status as JSON.

## Repository layout

```
firmware/
  STLink/            Firmware source (Arduino sketch, built with PlatformIO)
  lib/cspot/         cspot + bell (Spotify Connect engine), with STLink changes marked "STLINK mod"
  lib/ESP32-audioI2S/ ESP32-audioI2S library (internet radio)
  platformio.ini     Build settings
  lib_includes.py    Build helper
stl/                 3D-printable case
docs/flash/          Web installer (GitHub Pages)
docs/firmware/       Firmware image used by the web installer
docs/media/          Photos and screenshots used in this README
```

## Credits

- [cspot](https://github.com/feelfreelinux/cspot) and bell by feelfreelinux and contributors (GPL-3.0): the Spotify Connect engine.
- [librespot](https://github.com/librespot-org/librespot) (MIT): reference for the login5, client-token and hashcash flows.
- [ESP32-audioI2S](https://github.com/schreibfaul1/ESP32-audioI2S) by schreibfaul1 (GPL-3.0): internet radio playback.
- Tremor (Xiph.Org, BSD), nanopb (zlib), cJSON (MIT), picohttpparser (MIT).
- Built with the help of AI assistants: Claude (Anthropic) and Gemini (Google), which helped solve the fast seek of the time bar.

## License

STLink is free software, released under the **GNU General Public License v3.0** (see [LICENSE](LICENSE)), the same license as cspot, which it is built on. You can use, study, change and share it. If you distribute a modified version or a binary, you must also make its source code available under the same license.

Bose, SoundTouch and Wireless Link are trademarks of Bose Corporation. Spotify is a trademark of Spotify AB. This project is not affiliated with or endorsed by either company. Use it at your own risk.

## The perfect companion: S_TOUCH_PRO

*STLink works on its own · with S_TOUCH_PRO your whole ecosystem runs at 100%*

STLink alone is only a Spotify Connect speaker: you control it from the Spotify app and its buttons do nothing. Add **[S_TOUCH_PRO](https://github.com/morris-v/S_TOUCH_PRO)** and every speaker in the house comes alive together: **presets 1-6 on every speaker, internet radio, Spotify, alarms and multiroom** with your SoundTouch 10, 20, 30 and every STLink, all from one WebApp and the original buttons.

It keeps your SoundTouch speakers working after the end of the Bose cloud, on a 3 to 5 USD ESP32. **LOCAL FIRST · PRESS & PLAY.**

<p align="center"><b><a href="https://github.com/morris-v/S_TOUCH_PRO">Go to the S_TOUCH_PRO project →</a></b></p>