# Wiring the A–E anti-brick gate into the FX3A daemon

`og_safety.{c,h}` is the mandatory anti-brick spine. It is standalone and host-tested
(`tests/og_safety_test.c`, 10/10 — Rules A–E + storm + broken-claim + trace) and cross-compiles
clean for aarch64. This note says exactly where it plugs into `opengated.c` for FX3A.

## Config
```c
static const struct og_safety_cfg OG_CFG = {
    .setting_dir = "/setting",       /* nflasha2 vfat, writable, survives power-cycle */
    .ram_dir     = "/tmp_wbshd",     /* RAM, wiped every cold boot */
    .daemon_path = "/setting/opengated",
};
```

## Boot path (the `--from-fserr` entry, before ANY patch step)

Replace the current `flock(OG_LOCK_PATH)` gate with the Rule-D claim and run the gate first
(Rule E: nothing is applied before Rules A and B are read):

```c
/* Rule D — one helper per boot. */
if (og_claim_boot(&OG_CFG) != OG_CLAIM_WON) return 0;   /* another instance owns this boot */

int card = card_present();   /* 1 if any SD/CFexpress is present. NOTE: on the FX3A the card is
                                NOT in /proc/mounts — im.elf opens it as a raw block device, and
                                CFexpress enumerates as NVMe. card_present() scans /proc/partitions
                                for an mmc OR nvme device and/or reads /dev/nvme0n1p1. */

switch (og_safety_gate(&OG_CFG, card)) {
case OG_ACT_REMOVE:                 /* Rule A/B/C tripped */
    og_remove_self(&OG_CFG);        /* unlink /setting/opengated; next boot is 100% stock */
    return 0;
case OG_ACT_RUN_STOCK:              /* first no-card boot: apply nothing, stay installed */
    return 0;
case OG_ACT_PROCEED:
    break;
}

/* Only now read the SD overrides + /setting/open_gate.dat to choose the mode. */
uint32_t mode = decide_mode();      /* OPENGATE.OFF > .PB > .ON > persisted */
if (mode == OG_MODE_OFF) return 0;  /* stock requested: no write, no attempt note */

/* Rule B — note the attempt immediately before the first write. */
if (og_note_attempt(&OG_CFG) < 0) { og_remove_self(&OG_CFG); return 0; }

if (reconcile(&libs, &im, mode) != OG_OK) { /* existing guarded apply + rollback */ ... }
```

## Clearing the crash note (Rule B, same process)

In the existing poll loop, after a successful apply, record a timestamp and clear exactly once when
the camera application (the `im.elf` pid the daemon already tracks) has stayed up ≥ 60 s since the
last patch step:

```c
if (applied && !attempts_cleared && im_pid_alive(im.pid) &&
    (now_monotonic() - last_apply_ts) >= 60) {
    og_clear_attempts(&OG_CFG);
    attempts_cleared = 1;
}
```
If the camera crashes/reboots before 60 s elapse, the note survives on `/setting` and counts toward
Rule B on the next boot. The C1 toggle watcher runs as today, after this point.

## What this guarantees on the FX3A

- A patch that wedges the camera removes itself after **two** crashes → camera boots 100% stock →
  reachable again over USB. No `/usr` write, no remount, ever (the guarded hook goes inert).
- Two no-card boots in a row are the **no-computer escape** (battery out, card out, power on; twice).
- Any counter doubt removes (a wrong count costs a reinstall, never a camera).
- Only one helper applies per boot; even if the claim were broken, the counter bounds applies to two
  then removes.

## Validation status (honest — read before flashing)

**Done:**
- The anti-brick gate `og_safety.{c,h}` passes its host test suite (Rules A–E + storm + broken-claim
  + trace) and the A–E emulation on the exact aarch64 bytes of this build (25/25). USB install/uninstall
  selftests pass (15/15 refusals each).
- The two previously live-only unknowns are **resolved on the real body**: the C1 key code is
  **`0x66`** (confirmed by the on-camera InfraInput scan), and the stored-record RAM base is resolved
  live each boot by `l5_resolve_records()`.
- **RAM-first on the real FX3A, then flash:** done — the loader was validated from a RAM disk and then
  flashed on a real body, where the C1 toggle and Open Gate 3:2 work.

**NOT done — know this before flashing a camera that cost several thousand:**
- There is **no full daemon-level emulation** of the real `opengated` boot path under the
  storm / broken-claim / power-on sequences beyond the in-process A–E prototype and the host tests
  above. The kit's trace-test and reference-image engine suites were not runnable in this environment.
- There is **no valid offline recovery backup** (no good bootrom dump). The practical safety net is the
  A–E auto-removal (two bad boots, or two no-card cold boots, uninstall the loader with no computer),
  the manual uninstaller, and the fact that all imaging changes are RAM-volatile (a battery pull
  reverts them). An untested start-up loader can still wedge a boot; treat flashing as at-your-own-risk
  and keep the RAM test + uninstall paths in mind.
