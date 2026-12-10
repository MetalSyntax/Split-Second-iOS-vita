# Split/Second · PS Vita Port (Ko-Fi Early Access)

Native port of **Split/Second** (Disney / Black Rock Studio, iOS v1.4.0) for PlayStation Vita and PlayStation TV, powered by a custom 32-bit ARM Mach-O loader and **vitaGL**.

> **Disclaimer:** Game files are **never** distributed. You must provide your own legally obtained, decrypted iOS IPA (`cryptid 0`).

---

## 📦 Package Contents

- `splitsecond.vpk` — PS Vita application package (`PSVSPLSEC`, clean LiveArea without `pic0.png`)
- `tools/stage_data.sh` — Data staging script (extracts bundle resources and generates `rebase.bin`)
- `tools/macho_prep.py` — Mach-O analyzer & rebase table generator
- `tools/deploy_data.py` — Incremental FTP uploader for `ux0:data/splitsecond/`
- `KOFI_RELEASE.md` — This guide

---

## 📋 Prerequisites

- PS Vita / PS TV with **HENkaku / Enso**
- **`kubridge.skprx`** enabled under `*KERNEL` in `ur0:tai/config.txt`
- **`libshacccg.suprx`** in `ur0:data/` (extractable via ShaRKBR33D)
- A decrypted copy of **Split/Second v1.4.0** for iOS (`*.ipa`, `cryptid == 0`)

---

## 🛠️ Installation & Data Setup

1. **Install the VPK:** Copy `splitsecond.vpk` to your PS Vita and install it via **VitaShell**.
2. **Extract your IPA:** Unzip your decrypted `.ipa` and locate `Payload/splitsecond.app`.
3. **Stage the data** (on macOS/Linux):
   ```bash
   chmod +x tools/stage_data.sh
   ./tools/stage_data.sh /path/to/Payload/splitsecond.app
   ```
   This generates `ux0_data/splitsecond/` containing `splitsecond.app/`, `rebase.bin`, `saves/`, and `logs/`.
4. **Copy data to the PS Vita:**
   Transfer `ux0_data/splitsecond/` to `ux0:data/splitsecond/` via VitaShell USB/FTP (or `python3 -I tools/deploy_data.py`).
5. **Launch** **Split Second** from the LiveArea!

### Expected `ux0:data/splitsecond/` layout

```text
ux0:data/splitsecond/
├── splitsecond.app/     <- Game bundle (executable + assets)
├── rebase.bin           <- Generated rebase table
├── saves/               <- Save data
└── logs/                <- Runtime logs (splitsecond_NNN.log)
```

---

## 🎮 Controls

| Vita Input | Action |
| :--- | :--- |
| **Gyroscope / Accelerometer** | Tilt steering |
| **Left Analog Stick / D-Pad (◄ ►)** | Steering |
| **Cross (✕)** | Accelerate |
| **Square (□)** | Brake / Reverse |
| **Triangle (△)** | Level 2 Power Play |
| **Circle (○)** | Level 1 Power Play |
| **L** | Drift |
| **R** | Look Back |
| **Start** | Pause |
| **Front Touchscreen** | Menus & UI navigation |

*Note: On-screen virtual HUD buttons are hidden (0% opacity) for a clean gameplay view.*

---

## 🐛 Reporting Issues

If you encounter a crash or graphical/audio issue, please share:
- The latest log from `ux0:data/splitsecond/logs/splitsecond_NNN.log`
- Any `.psp2dmp` crash dump generated in `ux0:data/`

---

## ☕ Support

Thank you for supporting on **Ko-fi** ([ko-fi.com/metalsyntax](https://ko-fi.com/metalsyntax))! Your support directly funds ongoing PS Vita ports and optimizations.
