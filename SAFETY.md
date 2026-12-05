# Loader safety rules

The permanently-flashed loader (`/setting/opengated`) follows a strict set of rules so that a failed
or interrupted modification can never leave the camera unbootable, and so that it can always be
removed — even with no computer attached. These rules are referenced throughout the source.

## Capability limits (§1–§6)

A loader may only:

1. **Read** anything it needs (firmware, process memory, device nodes).
2. **Write its own files** on the RAM disk (`/tmp_wbshd`).
3. **Write camera memory** only through the SHA-256-pinned step libraries, at the pinned sites, each
   guarded by an old-value check (refuse if the current bytes are not the expected stock bytes).
4. **Create and delete its own two counter files** (see Rules A–E).
5. **Remove itself** (unlink the loader and its boot line).

It must **not** touch formatting, partitioning, raw block writes, the firmware images, or the
bootloader. It must **never** weaken a safety check to make something pass. It must **never** write the
imaging tables while the camera is in Movie mode (the live video pipeline). RAM-first validation on the
real body is required before any flash.

## Anti-brick gate (Rules A–E)

Two empty counter files are used as a watchdog. On every boot, before any change is applied:

- **Rule A** — If no card is present on the first such boot, run stock (apply nothing) but stay
  installed. This guarantees a recovery boot that touches nothing.
- **Rule B** — A note is written before the first write of a boot and cleared once the camera app has
  stayed up for ~60 s. An uncleared note means the previous boot did not survive.
- **Rule C** — Two uncleared notes (or any impossible/unreadable counter state) → **remove the loader**
  on this boot: the next boot is 100% stock, no computer required.
- **Rule D** — Exactly one helper runs per boot, decided by a claim only one process can win.
- **Rule E** — Counters are read and the decision is made *before* anything is applied.

Net effect: two bad boots in a row, or two no-card cold boots, uninstall the loader automatically. The
manual uninstaller restores the stock boot script in place and deletes the loader and its counters.
