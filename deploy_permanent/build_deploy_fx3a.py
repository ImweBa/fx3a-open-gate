#!/usr/bin/env python3
"""FX3A 2.02 port of build_deploy.py.

Build the standalone /setting/opengated daemon (opengated_fx3a.c + og_safety.c, the A-E anti-brick
spine wired in) + the exact 503-byte IN-PLACE /usr/bin/startBTCore.sh, generate og_payload.h, compile
the guarded libJit_fx3_install.so / libJit_fx3_uninstall.so / libJit_fx3_status.so, verify the
freestanding C SHA-256 bit-for-bit on the host, and pin the SHA-256s into run_deploy_fx3a.py.

Port notes vs the FX3 7.02 build (why this is a thin fork, not a rewrite):
  - installer.c is byte-identical: the 4 files it pins (startBTCore.sh 503 B, fserr.sh 707 B,
    get_finger_print.sh 168 B, libIMDB.so 71536 B) are ALL byte-for-byte identical between FX3A 2.02
    and FX3 7.02 (verified: same size, same SHA-256). So every SHA pin in installer.c is already
    correct for FX3A -- zero pin changes.
  - The daemon is the only FX3A-specific payload: opengated_fx3a.c includes the FX3A
    emu/build/fx3_sites.h (598 sites / 38 guards verified byte-for-byte on FX3A) and links og_safety.c.
  - The USB kit (fx3-open-gate-test) already supports FX3A natively (set_target_firmware("2.02") ->
    MODEL ILME-FX3A, BUILD fx3a_202); DeviceInfo.xml is byte-identical. run_deploy_fx3a.py selects it.

Prerequisites:
  - Python 3.10+ with `ziglang` installed (`pip install ziglang`)
  - FX3A_UNPACKED_DIR (or FX3_UNPACKED_DIR) -> unpacked FX3A 2.02 `0700_part_image/dev` directory
  - FX3_KIT_DIR -> a local clone of ArcaneLantern/fx3-open-gate-test (for run_deploy_fx3a.py at runtime)
"""
import hashlib
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent                                   # fx3a-permanent
SITES_H = REPO / "emu" / "build" / "fx3_sites.h"     # FX3A sites (already generated + verified)

# FX3A 2.02 stock fingerprints for the files installer.c cleans up / pins.
# These are the SAME values as FX3 7.02 -- confirmed byte-for-byte identical on the FX3A tree.
FX3A_STOCK = {
    "startBTCore.sh": (503,   "e3fabc3c31bafb472b5f3e83d36c2e0c0fa5d1c717e7de64ca75b9ab0f9117b1"),
    "fserr.sh":       (707,   "f34eabc41d2603f8e57e1927cf79fb927d4f1700ddfbd2aa622e087e4ca62c13"),
    "get_finger_print.sh": (168, "845f5d3c5d6827e9719321d0898e8199aeae4f6979922f1da8b45d0b8c1e0ff8"),
    "libIMDB.so":     (71536, "6ceaea432bc7c4645897c2f1272941b33b0c04115ec62ffa000b37faf3d8517d"),
}


def find_unpacked_dev() -> Path:
    env = os.environ.get("FX3A_UNPACKED_DIR") or os.environ.get("FX3_UNPACKED_DIR")
    candidates = []
    if env:
        candidates.append(Path(env))
    candidates.extend([
        REPO.parent / "fx3a_202_unpacked/firmware.tar_unpacked/0700_part_image/dev",
    ])
    for cnd in candidates:
        if (cnd / "nflasha15_unpacked/bin/startBTCore.sh").is_file():
            return cnd
    raise SystemExit(
        "Could not locate unpacked FX3A 2.02 firmware (nflasha15_unpacked/bin/startBTCore.sh).\n"
        "Set FX3A_UNPACKED_DIR=/path/to/fx3a_202_unpacked/firmware.tar_unpacked/0700_part_image/dev"
    )


def sha256(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def emit_byte_array(lines: list[str], name: str, data: bytes):
    digest = hashlib.sha256(data).digest()
    lines.append(f"#define {name}_LEN {len(data)}u")
    lines.append(f"static const uint8_t {name}_SHA256[32] = {{")
    lines.append("    " + ",".join(f"0x{b:02x}" for b in digest[:16]) + ",")
    lines.append("    " + ",".join(f"0x{b:02x}" for b in digest[16:]))
    lines.append("};")
    lines.append(f"static const uint8_t {name}[{len(data)}] = {{")
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        lines.append("    " + ",".join(f"0x{b:02x}" for b in chunk) + ",")
    lines.append("};")


def main():
    dev = find_unpacked_dev()
    n15 = dev / "nflasha15_unpacked"
    stock_bt_path   = n15 / "bin/startBTCore.sh"
    stock_fs_path   = n15 / "bin/fserr.sh"
    stock_gfp_path  = n15 / "bin/get_finger_print.sh"
    stock_imdb_path = n15 / "lib/libIMDB.so"

    # 0. Re-assert FX3A stock fingerprints == installer.c pins (fail loud if the tree is wrong firmware)
    for leaf, (sz, want) in FX3A_STOCK.items():
        p = {"startBTCore.sh": stock_bt_path, "fserr.sh": stock_fs_path,
             "get_finger_print.sh": stock_gfp_path, "libIMDB.so": stock_imdb_path}[leaf]
        data = p.read_bytes()
        assert len(data) == sz and sha256(data) == want, (
            f"FX3A stock {leaf} mismatch: size={len(data)} sha256={sha256(data)} "
            f"(expected {sz}/{want}). Wrong firmware tree or installer.c pins stale.")
    print("PASS  all 4 FX3A stock fingerprints match installer.c pins (byte-identical to FX3 7.02)")

    if not SITES_H.is_file():
        raise SystemExit(f"Missing FX3A sites header: {SITES_H}\nRun emu/gen_sites.py against the FX3A tree first.")

    # 1. Build the standalone AArch64 /setting/opengated: opengated_fx3a.c + og_safety.c.
    #    This is the FULL (diagnostic) daemon, embedded by the ram-apply/ramtest/probe USB launchers
    #    only -- it is NEVER flashed (the flashed one is opengated_lean below). Built -Os so the
    #    diagnostic launchers stay under LIB_MAX now that L5 carries the stored-record logic/data;
    #    the boot/reconcile logic is identical source to the lean -O2 build.
    daemon_bin = HERE / "opengated"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu.2.17", "-std=gnu11", "-Os",
        "-Wall", "-Wextra", "-Werror",
        "-Wl,-s", "-Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1",
        str(HERE / "opengated_fx3a.c"), str(HERE / "og_safety.c"), "-ldl", "-o", str(daemon_bin),
    ], check=True)
    daemon_bytes = daemon_bin.read_bytes()
    print(f"BUILT opengated (FX3A, A-E wired): {len(daemon_bytes):,} B, sha256={sha256(daemon_bytes)}")

    # 2. Construct the EXACT 503-byte IN-PLACE /usr/bin/startBTCore.sh (same inode/block/size).
    stock_bt = stock_bt_path.read_bytes()
    assert len(stock_bt) == 503, f"unexpected startBTCore.sh size {len(stock_bt)} != 503"
    assert sha256(stock_bt) == FX3A_STOCK["startBTCore.sh"][1], "startBTCore.sh SHA-256 does not match FX3A 2.02!"
    patched_bt = (
        b"#!/bin/sh\n"
        b"echo>/tmp/og_bt.log\n"
        b"(n=0;while [ ! -x /setting/opengated ] && [ $n -lt 60 ];do sleep 1;n=$((n+1));done;/setting/opengated --from-fserr </dev/null >/dev/null 2>&1)&\n"
        b"/usr/bin/btproperty.elf &\n"
        b"while :\n"
        b"do\n"
        b"    pidof btproperty.elf > /tmp_bt/bsa_s_pid\n"
        b"    invalid=`cat /tmp_bt/bsa_s_pid | grep -c \"\\s\"`\n"
        b"    if [ \"$invalid\" = \"0\" ];\n"
        b"    then\n"
        b"        if [ -s /tmp_bt/bsa_s_pid ];\n"
        b"        then\n"
        b"            break\n"
        b"        else\n"
        b"            :\n"
        b"        fi\n"
        b"    else\n"
        b"        :\n"
        b"    fi\n"
        b"done\n"
    )
    pad = len(stock_bt) - len(patched_bt)
    assert pad >= 2, f"patched startBTCore.sh too long ({len(patched_bt)} > {len(stock_bt)})"
    patched_bt = patched_bt + b"#" + b" " * (pad - 2) + b"\n"
    assert len(patched_bt) == 503
    patched_bt_path = HERE / "bt_inplace.sh"
    patched_bt_path.write_bytes(patched_bt)
    print(f"BUILT bt_inplace.sh: EXACT {len(patched_bt)} B, sha256={sha256(patched_bt)}")

    # 3. Emit og_payload.h (daemon bytes + patched startBTCore.sh, both with SHA-256).
    lines = [
        "/* Auto-generated by build_deploy_fx3a.py -- FX3A /setting/opengated + exact 503B in-place startBTCore.sh */",
        "#pragma once",
        "#include <stdint.h>",
    ]
    emit_byte_array(lines, "OG_DAEMON_PAYLOAD", daemon_bytes)
    lines.append("#define OG_DAEMON_LEN OG_DAEMON_PAYLOAD_LEN")
    lines.append("#define OG_DAEMON_SHA256 OG_DAEMON_PAYLOAD_SHA256")
    emit_byte_array(lines, "OG_BT_INPLACE", patched_bt)
    (HERE / "og_payload.h").write_text("\n".join(lines) + "\n", encoding="utf8")
    print("WROTE og_payload.h")

    # 3a2. Emit og_bt_stock.h (the 503-byte factory-stock startBTCore.sh + SHA). Embedded ONLY by the
    #      uninstall lib (which has plenty of headroom), so uninstall can always restore stock in-place
    #      even when /setting was wiped by a factory reset (no pre-existing backup needed).
    bt_stock_lines = [
        "/* Auto-generated by build_deploy_fx3a.py -- factory-stock /usr/bin/startBTCore.sh (503 B) */",
        "#pragma once",
        "#include <stdint.h>",
    ]
    emit_byte_array(bt_stock_lines, "OG_BT_STOCK", stock_bt)
    (HERE / "og_bt_stock.h").write_text("\n".join(bt_stock_lines) + "\n", encoding="utf8")
    print("WROTE og_bt_stock.h")

    # 3b. Build the LEAN daemon (-DOG_LEAN: diagnostic modes --self-check/--probe/--ram-apply compiled
    #     out) for the permanently-flashed install/uninstall libs, so they stay under LIB_MAX. The boot
    #     path and shared reconcile/dom_write logic are identical to the full daemon above.
    daemon_lean_bin = HERE / "opengated_lean"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu.2.17", "-std=gnu11", "-O2",
        "-Wall", "-Wextra", "-Werror", "-DOG_LEAN",
        "-Wl,-s", "-Wl,--dynamic-linker=/lib/ld-linux-aarch64.so.1",
        str(HERE / "opengated_fx3a.c"), str(HERE / "og_safety.c"), "-ldl", "-o", str(daemon_lean_bin),
    ], check=True)
    daemon_lean_bytes = daemon_lean_bin.read_bytes()
    print(f"BUILT opengated_lean (flashed daemon, no diag modes): {len(daemon_lean_bytes):,} B, "
          f"sha256={sha256(daemon_lean_bytes)}")
    lean_lines = [
        "/* Auto-generated by build_deploy_fx3a.py -- LEAN /setting/opengated (no diagnostic modes) */",
        "#pragma once",
        "#include <stdint.h>",
    ]
    emit_byte_array(lean_lines, "OG_DAEMON_PAYLOAD", daemon_lean_bytes)
    lean_lines.append("#define OG_DAEMON_LEN OG_DAEMON_PAYLOAD_LEN")
    lean_lines.append("#define OG_DAEMON_SHA256 OG_DAEMON_PAYLOAD_SHA256")
    emit_byte_array(lean_lines, "OG_BT_INPLACE", patched_bt)
    (HERE / "og_payload_lean.h").write_text("\n".join(lean_lines) + "\n", encoding="utf8")
    print("WROTE og_payload_lean.h")

    # V8: slot-51 launcher (libopengate.so) removed -- a new /usr file does not survive the warm-boot
    # resume, so it was dropped. V8 launches the daemon only from the in-place startBTCore.sh hook (V3).

    # 4. Verify the freestanding C SHA-256 bit-for-bit on the host against hashlib.
    host_bin = HERE / ("sha_host_test.exe" if os.name == "nt" else "sha_host_test")
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-O2", "-Wall", "-Wextra", "-DMODE_UNINSTALL=0", "-DHOST_SHA_TEST=1",
        str(HERE / "installer.c"), "-o", str(host_bin),
    ], check=True)
    for target_p in (daemon_bin, stock_bt_path, patched_bt_path, stock_fs_path, stock_gfp_path, stock_imdb_path):
        want = sha256(target_p.read_bytes())
        got = subprocess.check_output([str(host_bin), str(target_p)], text=True).strip()
        assert got == want, f"SHA-256 mismatch on {target_p.name}: got={got} want={want}"
        print(f"  PASS  C sha256 matches hashlib on {target_p.name}: {got[:16]}...")
    host_bin.unlink()

    # 5. Cross-compile AArch64 libJit_fx3_install.so / libJit_fx3_uninstall.so / libJit_fx3_status.so.
    shas = {}
    for name, mode in (("libJit_fx3_install.so", 0), ("libJit_fx3_uninstall.so", 1)):
        out_p = HERE / name
        subprocess.run([
            sys.executable, "-m", "ziglang", "cc",
            "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
            "-Wall", "-Wextra", "-Werror",
            "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
            "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
            "-Wl,-s", "-Wl,-z,max-page-size=4096",
            f"-DMODE_UNINSTALL={mode}", "-DOG_LEAN_PAYLOAD",
            str(HERE / "installer.c"), "-o", str(out_p),
        ], check=True)
        sz = out_p.stat().st_size
        assert sz <= 65520, f"{name} is {sz} B > LIB_MAX (65520 B)!"
        h = sha256(out_p.read_bytes())
        shas[name] = h
        print(f"  BUILT {name}: {sz:,} B (<= 65,520 B) sha256={h}")

    # V8: libJit_fx3_slot51.so removed (slot-51 launcher dropped -- see note above).

    status_p = HERE / "libJit_fx3_status.so"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-Wl,-s", "-Wl,-z,max-page-size=4096",
        str(HERE / "status_check.c"), "-o", str(status_p),
    ], check=True)
    shas["libJit_fx3_status.so"] = sha256(status_p.read_bytes())
    print(f"  BUILT libJit_fx3_status.so: {status_p.stat().st_size:,} B sha256={shas['libJit_fx3_status.so']}")

    # 5b. Cross-compile libJit_fx3_ramtest.so (RAM-ONLY transient loader test; embeds the SAME daemon
    #     via og_payload.h, writes it to the /tmp_wbshd tmpfs and launches it --ram-test; zero flash).
    ramtest_p = HERE / "libJit_fx3_ramtest.so"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-Wl,-s", "-Wl,-z,max-page-size=4096",
        str(HERE / "ramtest.c"), "-o", str(ramtest_p),
    ], check=True)
    rsz = ramtest_p.stat().st_size
    assert rsz <= 65520, f"libJit_fx3_ramtest.so is {rsz} B > LIB_MAX (65520 B)!"
    shas["libJit_fx3_ramtest.so"] = sha256(ramtest_p.read_bytes())
    print(f"  BUILT libJit_fx3_ramtest.so: {rsz:,} B (<= 65,520 B) sha256={shas['libJit_fx3_ramtest.so']}")

    # 5c. Cross-compile libJit_fx3_probe.so (READ-ONLY FX3A 2.02 offset-validation probe; embeds the
    #     SAME daemon via og_payload.h, writes it to /tmp_wbshd and runs it --probe; zero flash, zero
    #     camera writes -- reads coprocessor guards at the corrected -0x108000 addresses, dumps the RAM
    #     regions, and captures the live C1 keycode).
    probe_p = HERE / "libJit_fx3_probe.so"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-Wl,-s", "-Wl,-z,max-page-size=4096",
        str(HERE / "probe.c"), "-o", str(probe_p),
    ], check=True)
    psz = probe_p.stat().st_size
    assert psz <= 65520, f"libJit_fx3_probe.so is {psz} B > LIB_MAX (65520 B)!"
    shas["libJit_fx3_probe.so"] = sha256(probe_p.read_bytes())
    print(f"  BUILT libJit_fx3_probe.so: {psz:,} B (<= 65,520 B) sha256={shas['libJit_fx3_probe.so']}")

    # 5c2. Cross-compile libJit_fx3_compat.so (READ-ONLY body-COMPATIBILITY check to share with other
    #      FX3/FX3A owners; embeds the SAME daemon via og_payload.h, writes it to /tmp_wbshd and runs
    #      it --compat-check; classifies guards + sites per group, verdict COMPAT=YES/NO; zero flash).
    compat_p = HERE / "libJit_fx3_compat.so"
    subprocess.run([
        sys.executable, "-m", "ziglang", "cc",
        "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
        "-Wall", "-Wextra", "-Werror",
        "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-Wl,-s", "-Wl,-z,max-page-size=4096",
        str(HERE / "compat.c"), "-o", str(compat_p),
    ], check=True)
    csz = compat_p.stat().st_size
    assert csz <= 65520, f"libJit_fx3_compat.so is {csz} B > LIB_MAX (65520 B)!"
    shas["libJit_fx3_compat.so"] = sha256(compat_p.read_bytes())
    print(f"  BUILT libJit_fx3_compat.so: {csz:,} B (<= 65,520 B) sha256={shas['libJit_fx3_compat.so']}")

    # 5d. Cross-compile the RAM-ONLY open-gate APPLY-TEST launchers (reversible, ZERO flash):
    #     one library per step limit s1..s5. All embed the SAME daemon via og_payload.h, write it to
    #     /tmp_wbshd, and run it `--ram-apply <N>`; the daemon replicates the kit's apply EXACTLY
    #     (L5->L16->L19->S16->I19, in order) up to step N, writing open-gate bytes only to live
    #     coprocessor/av-cam/libmpr RAM (cold boot reverts), rolling back on any write/liveness fail.
    #     s5 = the full faithful apply; s1..s4 isolate a destabilising step without a rebuild.
    for step in ("1", "2", "3", "4", "5"):
        name = f"libJit_fx3_ramapply_s{step}.so"
        out_p = HERE / name
        subprocess.run([
            sys.executable, "-m", "ziglang", "cc",
            "-target", "aarch64-linux-gnu", "-std=gnu11", "-O2",
            "-Wall", "-Wextra", "-Werror",
            f'-DRA_STEP="{step}"',
            "-fPIC", "-shared", "-fvisibility=hidden", "-nostdlib", "-ffreestanding",
            "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
            "-Wl,-s", "-Wl,-z,max-page-size=4096",
            str(HERE / "ramapply.c"), "-o", str(out_p),
        ], check=True)
        asz = out_p.stat().st_size
        assert asz <= 65520, f"{name} is {asz} B > LIB_MAX (65520 B)!"
        shas[name] = sha256(out_p.read_bytes())
        print(f"  BUILT {name}: {asz:,} B (<= 65,520 B) sha256={shas[name]}")

    # 6. Pin exact SHA-256s into run_deploy_fx3a.py.
    rd = HERE / "run_deploy_fx3a.py"
    if rd.is_file():
        txt = rd.read_text(encoding="utf8")
        txt = re.sub(r'INSTALL_SHA256 = "[0-9a-f]{64}"', f'INSTALL_SHA256 = "{shas["libJit_fx3_install.so"]}"', txt)
        txt = re.sub(r'UNINSTALL_SHA256 = "[0-9a-f]{64}"', f'UNINSTALL_SHA256 = "{shas["libJit_fx3_uninstall.so"]}"', txt)
        txt = re.sub(r'STATUS_SHA256 = "[0-9a-f]{64}"', f'STATUS_SHA256 = "{shas["libJit_fx3_status.so"]}"', txt)
        txt = re.sub(r'RAMTEST_SHA256 = "[0-9a-f]{64}"', f'RAMTEST_SHA256 = "{shas["libJit_fx3_ramtest.so"]}"', txt)
        txt = re.sub(r'PROBE_SHA256 = "[0-9a-f]{64}"', f'PROBE_SHA256 = "{shas["libJit_fx3_probe.so"]}"', txt)
        txt = re.sub(r'COMPAT_SHA256 = "[0-9a-f]{64}"', f'COMPAT_SHA256 = "{shas["libJit_fx3_compat.so"]}"', txt)
        for step in ("1", "2", "3", "4", "5"):
            txt = re.sub(rf'RAMAPPLY_S{step}_SHA256 = "[0-9a-f]{{64}}"',
                         f'RAMAPPLY_S{step}_SHA256 = "{shas[f"libJit_fx3_ramapply_s{step}.so"]}"', txt)
        rd.write_text(txt, encoding="utf8")
        print("Pinned all SHA-256s into run_deploy_fx3a.py.")
    else:
        print("NOTE  run_deploy_fx3a.py not found yet; SHA-256s to pin:")
        for k, v in shas.items():
            print(f"    {k} = {v}")


if __name__ == "__main__":
    main()
