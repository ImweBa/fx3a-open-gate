# FX3A Open Gate (permanent)

Permanent **Open Gate 3:2** recording for the **Sony ILME-FX3A** (firmware **2.02**), with matching
3:2 in-camera playback. Ported from the FX3 USB open-gate kit. Two-mode, finished build:

- **Normal 16:9 ⇄ Open Gate 3:2** — toggled by a **short press** of the **C1** button in **Photo** mode.
- A **reboot always returns to Normal** (nothing is stored across power cycles).

Zero Sony ELF binaries are modified on flash. The loader lives at `/setting/opengated` and is started
from a 503-byte in-place edit of `/usr/bin/startBTCore.sh`; the original is saved for exact restore.
All imaging changes are RAM-volatile (a battery pull clears them) and are never written while the video
pipeline is live.

> Unofficial. No affiliation with Sony. Use at your own risk — see [SAFETY.md](SAFETY.md).

## Requirements

- macOS, Python 3.10+.
- The companion **USB kit** (`fx3-open-gate-test`) available locally — place it beside this repo, or
  point `FX3_KIT_DIR` at it. Run the kit's `macos/setup.command` once first (builds its venv).
- The camera connected over USB and **not** in Movie mode.

## Use

Run the included `.command` launchers (double-click), or call the deploy script directly:

```bash
export FX3_KIT_DIR=/path/to/fx3-open-gate-test
sudo FX3_KIT_DIR="$FX3_KIT_DIR" "$FX3_KIT_DIR/macos/.venv/bin/python" -I -B deploy_permanent/run_deploy_fx3a.py ramtest --go --firmware 2.02
```

Recommended order:

1. **`ram_test.command`** — runs the loader from a RAM disk (writes nothing to flash; a cold boot
   clears it). Confirm the C1 short-press toggles Normal ⇄ Open Gate on your body first.
2. **`install.command`** — flashes the permanent loader (type `FLASH FX3A` to confirm).
3. **`uninstall.command`** — removes it and restores stock. Two no-card cold boots or two crashes also
   self-remove the loader automatically.
4. **`compat_check.command`** — read-only check that this body matches the recipe (safe to share).
5. **`status_check.command`** — read-only. If C1 does nothing, this shows whether the flashed loader
   launched this boot and reached its C1 poll loop (`boot_trace`, `boot_claim`, `card_probe`).

Deploy modes: `ramtest`, `install`, `uninstall`, `status`, `probe`, `compat`.

## Build from source (optional)

Prebuilt libraries are included, so building is not required. To rebuild you also need the unpacked
FX3A 2.02 firmware tree:

```bash
export FX3A_UNPACKED_DIR=/path/to/fx3a_202_unpacked/.../0700_part_image/dev
export FX3_KIT_DIR=/path/to/fx3-open-gate-test
python3 deploy_permanent/build_deploy_fx3a.py
```

The daemon source is `deploy_permanent/opengated_fx3a.c`; the anti-brick gate is `og_safety.c`
(see [SAFETY.md](SAFETY.md)); the sensor/site table is `emu/build/fx3_sites.h`.
