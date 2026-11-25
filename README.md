<h1 align="center">
  <img src="extras/livearea/pic0.png" alt="Split Second PS Vita Banner" width="700"><br>
  Split Second · PS Vita Port
</h1>

<p align="center">
  <b>Native port of Split Second (Disney / Black Rock Studio, iOS) for PlayStation Vita and PlayStation TV.</b>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/Platform-PS%20Vita%20%7C%20PS%20TV-003791.svg?style=flat-square&logo=playstation" alt="Platform" />
  <img src="https://img.shields.io/badge/Origin-iOS-000000.svg?style=flat-square&logo=apple" alt="Origin" />
  <img src="https://img.shields.io/badge/Title%20ID-PSVSPLSEC-ff69b4.svg?style=flat-square" alt="Title ID" />
  <img src="https://img.shields.io/badge/Engine-Black%20Rock%20Studio%20%2F%20Disney%20Arcade%20Racing-brightgreen.svg?style=flat-square" alt="Engine" />
  <img src="https://img.shields.io/badge/Renderer-vitaGL%20%28GLES%201.1%20%2F%202.0%29-orange.svg?style=flat-square" alt="Renderer" />
  <img src="https://img.shields.io/badge/Status-Untested%20on%20console-lightgrey.svg?style=flat-square" alt="Status" />
</p>

<p align="center">
  <a href="#-description">Description</a> •
  <a href="#-features">Features</a> •
  <a href="#-controls">Controls</a> •
  <a href="#-installation">Installation</a> •
  <a href="#-known-issues">Known Issues</a> •
  <a href="#-building-from-source">Build</a> •
  <a href="#-credits">Credits</a>
</p>

---

## 📖 Description

**Split Second** is an arcade racing game for iOS (bundle `com.disney.splitsecond`, IPA `Split Second v1.4.0 (IOS 3.0+).ipa`,
version 1.4.0). The game's engine is C++ on OpenGL ES 1.1 / 2.0, and the port notes identify it as the Black Rock Studio /
Disney Arcade Racing Engine.

This port runs the game's own 32-bit ARM Mach-O executable on the PS Vita through a custom **iOS Mach-O loader**. The loader
maps the executable at a fixed base address (`MACHO_SLIDE = 0x98000000`), applies the rebase table generated from the
decrypted binary, and binds the imports to native shims: Darwin libc and pthreads, Objective-C dispatch, OpenGL ES on
[vitaGL](https://github.com/Rinnegatamante/vitaGL) (`SOFTFP_ABI=1`), CoreAudio / OpenAL / AudioQueue on `sceAudioOut`, and
touch and motion input. The linked frameworks that the loader emulates include Foundation, UIKit, CoreGraphics, QuartzCore, AudioToolbox, OpenAL,
OpenGLES, CFNetwork, MediaPlayer and SystemConfiguration (full list in `PORTING_PLAN.md`).

---

## 🎮 Status & Playability

**Status: Untested on console.** The loader, the shims and the build are in place. The first run on a real PS Vita is the
next step (Phase 15 in `PORTING_PLAN.md`). No console log has been recorded yet.

- [ ] **Loader and bootstrap**: `macho_load()` maps `__TEXT` / `__DATA`, applies `rebase.bin` (6553 words) and binds the indirect symbol tables. *Not verified on console.*
- [ ] **Graphics**: vitaGL is built with `SOFTFP_ABI=1` and initialised at 960x544 (`vglInitExtended`). First frame on hardware is pending.
- [ ] **Touch and physical controls**: mapped in `source/input.c`; sensitivity and dead zones are pending hardware tuning.
- [ ] **Audio**: CoreAudio, AudioQueue and OpenAL routes to `sceAudioOut` (`source/coreaudio.c`); audio is not tested on console.
- [ ] **Video / FMV**: MediaPlayer symbols are registered; a safe skip for missing videos is pending.
- [ ] **Saves and language**: paths are redirected to `ux0:data/splitsecond/`; the system language is read with `sceAppUtilSystemParamGetInt`. Save persistence is not validated yet.
- [ ] **Performance**: the CPU / GPU overclock is set by default in `main.c` (444 MHz / 222 MHz); frame-rate monitoring on hardware is pending.
- [ ] **Options, trophies**: not started (Phases 12 and 13).

### Current state (from the port notes)

- Phases 1–4 and 14 are marked done in `port_progress.md`. Phases 5–11 have their software parts done; their hardware parts are pending.
- The build status is recorded as "in progress" in `port_progress.md`. <!-- TODO: confirm that `build/splitsecond.vpk` builds from the current tree -->
- The IPA's entry point is recorded as `LC_UNIXTHREAD` (`pc = 0x00043bfc`). The loader starts the C++ runtime, then the render and logic loop.

### Key Features & Improvements

- **Custom Mach-O loader**: parses the 32-bit ARM Mach-O, maps the segments, applies `rebase.bin`, and protects data symbols
  (`is_data_symbol`) with `make_unimpl_data` for ObjC classes and C++ vtables.
- **Dynamic entry point**: `macho_entry()` finds the entry point from the load commands.
- **Graphics**: GLES on vitaGL with a 960x544 native init; GLES function bindings in `source/gles.c`.
- **Audio**: CoreAudio, AudioQueue and OpenAL shims routed to `sceAudioOut` in `source/coreaudio.c`.
- **Input**: front touch scaled and translated to the logical screen space in `source/input.c`.
- **Overclock**: CPU 444 MHz and GPU 222 MHz by default.
- **Logging**: rotating on-device logs in `ux0:data/splitsecond/logs/splitsecond_NNN.log`.
- **Save and language**: saves and settings in `ux0:data/splitsecond/saves/`; the system language is detected at boot.

---

## ✨ Features

| Feature | Status | Notes |
| :--- | :---: | :--- |
| Boots to gameplay | 🧪 | Loader and C++ runtime start are implemented; not run on the console yet |
| Graphics / renderer | 🧪 | vitaGL SOFTFP build, 960x544 init, GLES bindings. First frame on hardware pending |
| Audio & music | 🧪 | CoreAudio / AudioQueue / OpenAL → `sceAudioOut`. Not tested on console |
| Video / cutscenes | 🧪 | MediaPlayer symbols registered; the safe skip for missing videos is pending |
| Physical buttons | 🧪 | Arcade scheme designed (see Controls); not tested on console |
| Analog sticks / camera | 🧪 | Left stick steers. Sensitivity and dead zones pending hardware tuning |
| Touch screen | 🧪 | Front touch scaled to the logical space; menu interaction not verified |
| Button remapping / port menu | ➖ | Not started (Phase 12) |
| Save data | 🧪 | Saves redirected to `ux0:data/splitsecond/saves/`; persistence not validated |
| Native trophies | ➖ | Not started (Phase 13) |
| Languages | 🧪 | System language read via `sceAppUtilSystemParamGetInt`; not verified |
| Performance | 🧪 | Overclock set by default (444 MHz CPU / 222 MHz GPU). No FPS measured |
| Online / IAP / ads | ➖ | Not documented as implemented <!-- TODO: confirm --> |
| PS TV | 🧪 | Not tested |

Legend: `✅ Working (verified on console) · 🧪 Implemented, not yet verified on console · 🟡 Partial · ❌ Not working · ➖ Not applicable · ❔ Not documented yet`

---

## 🎯 Controls

Planned arcade scheme from `port_progress.md` (Phase 7). Not tested on hardware yet.

| Vita input | Action |
| :--- | :--- |
| **Left stick** | Steer (LX) |
| **Cross (✕)** | Accelerate |
| **Square (□)** | Brake / reverse |
| **Triangle (△)** | Level 2 Power Play |
| **Circle (○)** | Level 1 Power Play |
| **L** | Drift |
| **R** | Look back |
| **Start** | Pause |
| **Front touchscreen** | Menus and interface (scaled to logical space) |

---

## 📋 Prerequisites

- A PS Vita or PS TV with **Custom Firmware** (HENkaku / Enso).
- [**kubridge**](https://github.com/TheOfficialFloW/kubridge) (`kubridge_stub` is linked by `CMakeLists.txt`).
- **`libshacccg.suprx`** in `ur0:data/` (extract it with ShaRKBR33D).
- A **legally obtained, decrypted** iOS IPA of Split Second v1.4.0. The main Mach-O must have `cryptid 0`.

---

## 📦 Installation

> The loader and tools in this repository do not contain the game. Stage your own IPA's contents locally.

### Target console layout (`ux0:data/splitsecond/`)

```text
ux0:data/splitsecond/
├── splitsecond.app/     <- Extracted iOS game bundle (.png, .caf, plist assets, data)
├── rebase.bin           <- Rebase table generated from the Mach-O
├── saves/               <- Game saves (mapped to the iOS Documents/ folder)
└── logs/                <- Runtime logs (splitsecond_001.log ... splitsecond_999.log)
```

### Steps (planned; not yet run on console)

1. Check the IPA: `tools/macho_prep.py` verifies `cryptid == 0` and generates `rebase.bin`.
2. Stage the bundle with `tools/stage_data.sh` (the port notes list `ux0_data/splitsecond/`).
3. Install the VPK (`splitsecond.vpk`) with VitaShell.
4. Copy the data with `tools/deploy_data.py` (incremental FTP to the console) or `psvita-toolkit deploy --data`.
5. Launch the game from the LiveArea and read the newest `splitsecond_NNN.log`.

---

## 🐛 Known Issues

- **Not run on a real console yet.** Everything in the status list is unverified on hardware.
- **Frame rate, audio, touch and saves** still need checks on the console.
- **Crash dumps and logs**: the runtime logs are written to `ux0:data/splitsecond/logs/`. System crash dumps are written to
  `ux0:data/`. Attach the newest log and dump when you report a problem.
- **Video**: the safe skip for missing videos is pending (Phase 9).

---

## 🔨 Building from Source

### Prerequisites

- [VitaSDK](https://vitasdk.org/) (`$VITASDK`) with `kubridge` and `taihen`.
- CMake 3.14+ and Make.
- The decrypted IPA, placed locally (never committed; `*.ipa` is git-ignored).

### Commands

```bash
# Build vitaGL with SoftFP ABI support (vendored in vendor/vitaGL)
cd vendor/vitaGL && ./build_vitagl.sh && cd ../..

# Configure and compile the VPK
cmake -B build
cmake --build build
```

The output is `build/splitsecond.vpk` and `build/eboot.bin`. A `build.sh` script is also included at the repository root.
<!-- TODO: describe what `build.sh` does -->

---

## 📁 Project Structure

- `source/`: the Mach-O loader and runtime. `macho.c` (loader), `asm.S` (guest-call trampolines), `darwin.c` / `darwin_printf.c`
  (libc, pthreads, printf), `objc.c` (Objective-C dispatch), `gles.c` and `vitagl_no_splash.c` (GLES on vitaGL), `coreaudio.c`
  (audio), `input.c` (touch and buttons), `patch.c` (game-specific hooks and POSIX / C++ shims), `cgbi.c` (CgBI PNG), `imports.c`,
  `main.c`, `log.c`.
- `tools/`: `macho_prep.py` (rebase table and checks), `annotate.py` (disassembly annotator), `cgbi_check.py`,
  `printf_check.py`, `stage_data.sh`, `deploy_data.py`.
- `vendor/vitaGL/`: vitaGL built with the softfp ABI.
- `extras/livearea/`: LiveArea assets (`icon0.png`, `pic0.png`, `bg0.png`, `startup.png`, `template.xml`).
- `docs/macho_report.txt`: Mach-O analysis report.
- `game_app`: symlink to the extracted game bundle (local only, git-ignored).
- `PORTING_PLAN.md`: porting plan, binary facts and phases. `port_progress.md`: progress log.

### iOS-on-Vita ABI rules

1. **`r9` is scratch on Darwin**: the loader is built with `-ffixed-r9`. Every jump into game code goes through `call_guest` / `call_guest6` in `source/asm.S`.
2. **SoftFP**: floats travel in `r0..r3`. vitaGL is built with `SOFTFP_ABI=1`. Shims that take `float` or `double` use the AAPCS attribute.
3. **4-byte stack**: iOS aligns `sp` only to 4 bytes. Every import or hook called from the game enters through `ml_align_call` before it touches newlib or vitaGL.
4. **Darwin printf**: 64-bit values are word-packed, not 8-aligned, and `%@` prints an `NSString*`. Game `printf` / `NSLog` calls go through `darwin_printf.c` (`tools/printf_check.py` validates them).
5. **ObjC messages**: `objc_msgSend_stret` handles struct returns. Unknown selectors log `[OBJC] unhandled -[Class sel]` and never fail silently.
6. **FairPlay DRM**: the Mach-O must be fully decrypted (`cryptid = 0`). Encrypted binaries crash with a Data Abort on load.

---

## 📜 Disclaimer

**Split Second** and **Disney** are trademarks of their respective owners. This project is unofficial and is not produced,
endorsed or sanctioned by them.

This repository does not contain the game's IPA, decrypted binaries, assets or other proprietary files. To run the port, you must
provide your own legally obtained copy of the game.

---

## ☕ Support My Work

This project is **free** and will stay free. If you enjoy it, a tip from **$1** helps me keep porting games to the PS Vita:

<p align="center">
  <a href="https://ko-fi.com/metalsyntax"><img src="https://ko-fi.com/img/githubbutton_sm.svg" alt="Support me on Ko-fi"></a>
</p>

- **Ko-fi:** [ko-fi.com/metalsyntax](https://ko-fi.com/metalsyntax)
- **PayPal:** [paypal.me/MetalSyntax](https://paypal.me/MetalSyntax)
- **Bitcoin (BTC):** `133HdCsaWxdjTfmwpgGVykByhNBV338uRc`

**Ko-fi supporters get:**
- **Early access** to new ports before their public release (test builds of upcoming projects).
- **Data preparation scripts and step-by-step guides** to set up your own game files for each new port.
- A say in which games I port next.

> Game files are never distributed. You always need your own legally obtained copy of the game.

---

## 👥 Credits

- **Black Rock Studio / Disney**: original developers and owners of *Split Second*.
- **MetalSyntax**: this port and the iOS Mach-O loader.
- **Rinnegatamante**: [vitaGL](https://github.com/Rinnegatamante/vitaGL) and the [`soloader-boilerplate`](https://github.com/Rinnegatamante/soloader-boilerplate) the loader series is based on.
- **TheFloW**: `kubridge` and the foundational Vita loading techniques.
- **Vita community**: to all developers and enthusiasts in the PS Vita homebrew community.

---

## 📄 License

No `LICENSE` file is included in this repository. <!-- TODO: choose and add a license, with the copyright holder and year. -->
