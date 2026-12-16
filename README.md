# Mega Man Regeared Up — Nintendo Switch Loader (`megamangg_nx`)

Native 64-bit (`AArch64`) Nintendo Switch homebrew loader for **Mega Man Regeared Up** by **Restart Team** 
https://restart-team.itch.io/mega-man-re-geared-up allowing you to play the Modern Android ARM64 version natively on Nintendo Switch running Atmosphere CFW.


> **Disclaimer (BYOA / BYOR):** This repository and its Releases provide **only** `megamangg_nx.nro` (the Nintendo Switch loader). It does **not** include the game APK, ROMs, graphics, or any copyrighted assets. You must download the official APK from Restart Team's itch.io page and supply your own legally dumped Game Gear ROM of Mega Man (GG) (USA).

---

## Setup on Nintendo Switch

1. Download **`megamangg_nx.nro`** from the **[Releases](../../releases)** tab.
2. Download the **Modern Devices** Android APK (**`MegaMan-ModernDevices.apk`**) from the official itch.io page:
   👉 **https://restart-team.itch.io/mega-man-re-geared-up**
3. Create `sd:/switch/megamangg/` on your Switch SD card and copy your files into it:

```text
sd:/switch/megamangg/
├── megamangg_nx.nro               # From the Releases tab
├── MegaMan-ModernDevices.apk      # From Restart Team's itch.io page (any *.apk filename works)
├── Mega Man (USA).gg              # Your legally dumped 512 KiB Game Gear ROM (any *.gg / *.bin / *.rom matching the Mega Man (Game Gear) USA ROM matching the SHA256 will work)
```

4. Launch **`megamangg_nx.nro`** from **Sphaira** or **Homebrew Menu** in **title-takeover (full RAM) mode** (hold `R` while launching a title, or install a forwarder).
   * Logs are written to `sd:/switch/megamangg/debug.log`.
   * Settings are saved to `sd:/switch/megamangg/options.txt`.

> **ROM Requirement:** The engine requires an uncompressed 512 KiB (`524,288` bytes) dump of **Mega Man (USA) (Game Gear)** with SHA-256:
> `b313e90469133da5d0d39f683cc098993c3b137458804dd0aafb173eb39cd98a`

---

## Controls

Controls follow the standard Nintendo layout and can be rebound inside the in-game **Options** menu upon launch (for both Player 1 and Player 2).


### Local 2-Player Co-op
* **Tested and working** for local 2-player play. **Online / Wi-Fi co-op is not supported yet.**
* Controllers follow Nintendo Switch's system player order (**Controller 1 / Handheld** = Player 1, **Controller 2** = Player 2).
* Set controller order from the Switch HOME menu under **Controllers → Change Grip/Order**.

---

## Building from Source

Requires **Docker** (uses the official `devkitpro/devkita64:latest` image):

```bash
# Standard build
./build.sh

# Build and embed the launcher icon from your APK (requires Python 3 + Pillow)
./build.sh /path/to/MegaMan-ModernDevices.apk

# Clean build artifacts
./build.sh clean
```

The compiled homebrew binary is output as `megamangg_nx.nro`.

### Updating When a New APK Releases
* If a new `MegaMan-ModernDevices.apk` update only changes gameplay, art, shaders, or engine internals without changing JNI signatures or adding new C/NDK/GL imports, you can simply replace the `.apk` on your SD card without updating `megamangg_nx.nro`.
* If a new APK fails to load, check `debug.log` — any newly imported symbols will be logged as `elf: UNRESOLVED symbol: <name>` and can be added to `source/shims.c`.

## AI Disclosure
This project was developed with the use of Gemini-4-Neon.

---

## Credits & Acknowledgments
* **Restart Team** — creators of [Mega Man Regeared Up](https://restart-team.itch.io/mega-man-re-geared-up)
* **devkitPro** & **switchbrew** (`devkitA64`, `libnx`, `switch-mesa`)
* **Google** - Gemini-4-Neon
