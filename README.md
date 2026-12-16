# Mega Man Regeared Up — Nintendo Switch Loader (`megamangg_nx`)

Native 64-bit (`AArch64`) Nintendo Switch homebrew loader for **Mega Man Regeared Up** by **Restart Team** (`org.megamangg.port`).

Instead of emulating Android, `megamangg_nx` loads `lib/arm64-v8a/libmegaman.so` directly from the official Android APK into Switch memory using `libnx`, translates its Bionic/NDK/JNI calls, and renders natively through `switch-mesa` (OpenGL ES 3.0) and `audout` (48 kHz PCM).

> **Disclaimer (BYOA / BYOR):** This repository and its Releases provide **only** `megamangg_nx.nro` (the Nintendo Switch loader). It does **not** include the game APK, ROMs, graphics, or any copyrighted assets. You must download the official APK from Restart Team's itch.io page and supply your own legally dumped Game Gear ROM.

---

## Features

* **Native AArch64 execution** of `lib/arm64-v8a/libmegaman.so` on Horizon OS
* **Handheld & Docked support** (720p native handheld, hardware-scaled docked)
* **Hardware GLES 3.0 shaders** — full support for the built-in `brickboyDMG` Game Boy / GBC LCD filters via `switch-mesa`
* **Native 48 kHz audio** via `audout` (zero resampling)
* **Nintendo Switch controller layout** (A/B and X/Y mapped to Nintendo labels, plus in-game control rebinding)
* **Local 2-Player Co-op (tested & working)** following Nintendo Switch's native player order (Controller 1 = Player 1, Controller 2 = Player 2; supports Pro Controllers, Dual Joy-Cons, Handheld, and single sideways Joy-Cons). *Note: Online / Wi-Fi co-op is not implemented yet.*
* **Optional NES soundtrack import** and **custom PNG art overrides**
* **Persistent settings** saved automatically to `options.txt`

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
├── Mega Man (USA).gg              # Your legally dumped 512 KiB Game Gear ROM (any *.gg / *.bin / *.rom matching SHA-256)
├── nes/                           # (Optional) Uncompressed NES ROMs for alternate music
│   ├── mm2.nes                    # Mega Man 2 (USA).nes
│   ├── mm4.nes                    # Mega Man 4 (USA).nes
│   └── mm5.nes                    # Mega Man 5 (USA).nes
└── art/                           # (Optional) PNG overrides matching assets/graficos/ paths
```

4. Launch **`megamangg_nx.nro`** from **Sphaira** or **Homebrew Menu** in **title-takeover (full RAM) mode** (hold `R` while launching a title, or install a forwarder).
   * Logs are written to `sd:/switch/megamangg/debug.log`.
   * Settings are saved to `sd:/switch/megamangg/options.txt`.

> **ROM Requirement:** The engine requires an uncompressed 512 KiB (`524,288` bytes) dump of **Mega Man (USA) (Game Gear)** with SHA-256:
> `b313e90469133da5d0d39f683cc098993c3b137458804dd0aafb173eb39cd98a`

---

## Controls

Controls follow the standard Nintendo layout and can be rebound inside the in-game **Options** menu (for both Player 1 and Player 2):

| Switch Input | Action |
| :--- | :--- |
| **D-Pad / Left Stick** | Move / Navigate menus |
| **A / B / X / Y** | Jump / Shoot / Special (Nintendo layout; rebindable) |
| **L / R / SL / SR / ZL / ZR** | Weapon cycle / shoulder actions |
| **`+` (Plus)** | Start / Pause |
| **`-` (Minus)** | Open / close Options menu |
| **Touchscreen** | Scroll Options menu (handheld) |
| **Hold `+` and `-` (1 sec)** | Save options and exit to Homebrew Menu |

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

---

## Credits & Acknowledgments
* **Restart Team** — creators of [Mega Man Regeared Up](https://restart-team.itch.io/mega-man-re-geared-up)
* **devkitPro** & **switchbrew** (`devkitA64`, `libnx`, `switch-mesa`)
