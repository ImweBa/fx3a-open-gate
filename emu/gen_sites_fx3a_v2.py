#!/usr/bin/env python3
"""Regenerate FX3A 2.02 fx3_sites.h for the 4-MODE daemon.

PRESERVES the proven open-gate recording recipe byte-for-byte by reading the EXISTING
fx3_sites_manifest.json (625 GRP_REC sites + 34 GRP_REC guards) verbatim, and APPENDS:
  - GRP_PB : avdec32_fx3_v2 in-camera 3:2 playback fix (14 av-cam.bin code words + 1 data word
             + 4 data guards), from the 'maj playback' repo. Verified against FX3A av-cam.bin.
  - GRP_NR : nrvoff_fx3_v1 (temporal 3DNR bypass) + nrsoff_fx3_v1 (spatial NR bypass), 2 CP RAM
             words + 6 guards (code guards verified against FX3A cpapp-b.bin; BSS guards ram-only).

Every file-backed stock byte is verified against the unpacked FX3A 2.02 firmware. Nothing here
writes to a camera; it only regenerates the C header + manifest consumed by the build.
"""
import hashlib, json, os
from pathlib import Path

HERE = Path(__file__).resolve().parent                      # fx3a-permanent/emu
SEARCH = HERE.parent.parent                                 # FX3-search
BUILD = HERE / "build"
MANIFEST_IN = BUILD / "fx3_sites_manifest.json.bak_625_rec" # pristine REC recipe (625 sites); idempotent input
DESIGNS = SEARCH / "maj playback" / "windows" / "tools" / "modding" / "designs"
DEV = SEARCH / "fx3a_202_unpacked" / "firmware.tar_unpacked" / "0700_part_image" / "dev"
AVCAM = DEV / "nflasha3_unpacked" / "av-cam.bin"
CPAPP = DEV / "nflasha8_unpacked" / "cpapp-b.bin"

CP_BASE = 0x108000
STORED_REC_ADDR = 0x01FDE5C4

DOM_CP, DOM_CP_STORED, DOM_AVCAM, DOM_LIBMPR, DOM_AVCAM_CODE = 0, 1, 2, 3, 4
GRP_REC, GRP_PB, GRP_NR = 1, 2, 3
STEP_ENUM = {"L5": 1, "L16": 2, "L19": 3, "S16": 4, "I19": 5, "AVDEC": 6, "NRV": 7, "NRS": 7, "NR": 7}

AVCAM_IMG = AVCAM.read_bytes()
CPAPP_IMG = CPAPP.read_bytes()
AVDEC_EXPECT_SHA = "0cb7e03a59b4ec3d7633664ab0f7a9477892d1aaf442b9db83a7e9a62a49bdaf"
assert hashlib.sha256(AVCAM_IMG).hexdigest() == AVDEC_EXPECT_SHA, "FX3A av-cam.bin sha mismatch!"


def verify_avcam(off, expect, label):
    got = AVCAM_IMG[off:off + len(expect)]
    assert got == expect, f"av-cam mismatch at {hex(off)} ({label}): got {got.hex()} want {expect.hex()}"


def verify_cp(addr, expect, label):
    """Verify a CP guard/site stock byte against cpapp-b.bin when file-backed; ram-only otherwise."""
    off = addr - CP_BASE
    if 0 <= off and off + len(expect) <= len(CPAPP_IMG):
        got = CPAPP_IMG[off:off + len(expect)]
        assert got == expect, f"cpapp mismatch at {hex(addr)} ({label}): got {got.hex()} want {expect.hex()}"
        return "file"
    return "ram-only"


def main():
    man = json.loads(MANIFEST_IN.read_text())
    # --- REC, preserved verbatim from the existing manifest ---
    sites = []   # (dom, grp, addr, old_bytes, new_bytes, step_str)
    guards = []  # (dom, grp, addr, expect_bytes, step_str)
    for s in man["sites"]:
        assert s["grp"] == GRP_REC, f"existing manifest unexpectedly has grp={s['grp']}"
        sites.append((s["dom"], GRP_REC, s["addr"], bytes.fromhex(s["old"]), bytes.fromhex(s["new"]), s["step"]))
    for g in man["guards"]:
        guards.append((g["dom"], GRP_REC, g["addr"], bytes.fromhex(g["bytes"]), g["step"]))
    n_rec_sites, n_rec_guards = len(sites), len(guards)

    # --- GRP_PB: avdec32_fx3_v2 playback fix (from maj playback) ---
    av = json.loads((DESIGNS / "avdec32_fx3_v2.json").read_text())
    assert av["artifact_sha256"] == AVDEC_EXPECT_SHA
    for s in av["code_sites"]:
        off = int(s["file_off"], 16)
        old_b, new_b = bytes.fromhex(s["old"]), bytes.fromhex(s["new"])
        assert len(old_b) == len(new_b) == 4, "avdec code word must be 4 bytes"
        verify_avcam(off, old_b, "avdec-code")
        sites.append((DOM_AVCAM_CODE, GRP_PB, off, old_b, new_b, "AVDEC"))
    for s in av["data_sites"]:
        off = int(s["file_off"], 16)
        old_b, new_b = bytes.fromhex(s["old"]), bytes.fromhex(s["new"])
        verify_avcam(off, old_b, "avdec-data")
        sites.append((DOM_AVCAM, GRP_PB, off, old_b, new_b, "AVDEC"))
    for g in av["data_guards"]:
        off = int(g["file_off"], 16)
        gb = bytes.fromhex(g["bytes"])
        verify_avcam(off, gb, "avdec-guard")
        guards.append((DOM_AVCAM, GRP_PB, off, gb, "AVDEC"))

    # --- GRP_NR: temporal (nrvoff) + spatial (nrsoff) ---
    for fn, step in (("nrvoff_fx3_v1.json", "NRV"), ("nrsoff_fx3_v1.json", "NRS")):
        d = json.loads((DESIGNS / fn).read_text())
        for s in d["sites"]:
            addr = int(s["ram_address"], 16)
            old_b, new_b = bytes.fromhex(s["old"]), bytes.fromhex(s["new"])
            assert len(old_b) == len(new_b)
            verify_cp(addr, old_b, f"{step}-site")   # ram-only for the BSS flag word
            sites.append((DOM_CP, GRP_NR, addr, old_b, new_b, step))
        for g in d["guards"]:
            addr = int(g["ram_address"], 16)
            gb = bytes.fromhex(g["bytes"])
            kind = verify_cp(addr, gb, f"{step}-guard")
            # Keep ONLY file-backed coprocessor-code guards. The daemon verifies every guard before
            # EVERY reconcile; an "adjacent BSS word" guard is a runtime word we cannot verify against
            # firmware and that other code may legitimately use, so including it could wrongly block
            # all modes. The flag word itself is already protected by the site's own old/new guard.
            if kind != "file":
                print(f"    skip ram-only {step} guard at {hex(addr)} (BSS, unverifiable)")
                continue
            guards.append((DOM_CP, GRP_NR, addr, gb, step))

    # --- overlap check across all sites (normalise code->avcam) ---
    seen = set()
    for dom, grp, addr, old_b, _new, step in sites:
        nd = DOM_AVCAM if dom == DOM_AVCAM_CODE else dom
        for k in range(len(old_b)):
            key = (nd, addr + k)
            assert key not in seen, f"overlapping site dom={dom} addr={hex(addr + k)} ({step})"
            seen.add(key)

    # --- pack pool: guards first, then sites (old+new) ---
    pool = bytearray()
    guard_rows = []
    for dom, grp, addr, eb, step in guards:
        off = len(pool); pool.extend(eb)
        guard_rows.append((dom, grp, len(eb), off, addr, step))
    site_rows = []
    for dom, grp, addr, ob, nb, step in sites:
        oo = len(pool); pool.extend(ob)
        no = len(pool); pool.extend(nb)
        site_rows.append((dom, grp, len(ob), STEP_ENUM[step], oo, no, addr, step))

    # --- emit header ---
    L = []
    L.append("/* Auto-generated by gen_sites_fx3a_v2.py -- FX3A 2.02 4-MODE daemon. */")
    L.append("/* REC recipe preserved verbatim from the proven 625-site manifest; GRP_PB = avdec32_fx3_v2 */")
    L.append("/* playback fix; GRP_NR = nrvoff+nrsoff. File-backed bytes verified vs unpacked FX3A 2.02. */")
    L.append("#ifndef FX3_SITES_H")
    L.append("#define FX3_SITES_H")
    L.append("#include <stdint.h>")
    L.append("")
    L.append("enum { DOM_CP = 0, DOM_CP_STORED = 1, DOM_AVCAM = 2, DOM_LIBMPR = 3, DOM_AVCAM_CODE = 4 };")
    L.append("enum { GRP_REC = 1, GRP_PB = 2, GRP_NR = 3 };")
    L.append(f"#define FX3_STORED_REC_ADDR 0x{STORED_REC_ADDR:08x}u")
    L.append(f"#define FX3_GUARD_COUNT {len(guard_rows)}u")
    L.append(f"#define FX3_SITE_COUNT  {len(site_rows)}u")
    L.append("")
    L.append("struct fx3_guard { uint8_t dom; uint8_t grp; uint8_t len; uint8_t _pad; uint16_t off; uint16_t _pad2; uint32_t addr; };")
    L.append("struct fx3_site  { uint8_t dom; uint8_t grp; uint8_t len; uint8_t step; uint16_t old_off; uint16_t new_off; uint32_t addr; };")
    L.append("enum { STEP_L5 = 1, STEP_L16 = 2, STEP_L19 = 3, STEP_S16 = 4, STEP_I19 = 5, STEP_MAX = 5, STEP_AVDEC = 6, STEP_NR = 7 };")
    L.append("")
    L.append(f"static const uint8_t FX3_POOL[{len(pool)}] = {{")
    for i in range(0, len(pool), 16):
        L.append("    " + ", ".join(f"0x{b:02x}" for b in pool[i:i + 16]) + ",")
    L.append("};")
    L.append("")
    L.append(f"static const struct fx3_guard FX3_GUARDS[{len(guard_rows)}] = {{")
    for dom, grp, ln, off, addr, step in guard_rows:
        L.append(f"    {{ {dom}, {grp}, {ln}, 0, {off}, 0, 0x{addr:08x}u }}, /* {step} */")
    L.append("};")
    L.append("")
    L.append(f"static const struct fx3_site FX3_SITES[{len(site_rows)}] = {{")
    for dom, grp, ln, st, oo, no, addr, step in site_rows:
        L.append(f"    {{ {dom}, {grp}, {ln}, {st}, {oo}, {no}, 0x{addr:08x}u }}, /* {step} */")
    L.append("};")
    L.append("#endif")
    (BUILD / "fx3_sites.h").write_text("\n".join(L) + "\n")

    # --- emit manifest ---
    summary = {
        "guard_count": len(guard_rows), "site_count": len(site_rows), "pool_bytes": len(pool),
        "stored_rec_addr": hex(STORED_REC_ADDR),
        "groups": {"GRP_REC": 1, "GRP_PB": 2, "GRP_NR": 3},
        "counts": {"rec_sites": n_rec_sites, "rec_guards": n_rec_guards,
                   "pb_sites": sum(1 for s in sites if s[1] == GRP_PB),
                   "pb_guards": sum(1 for g in guards if g[1] == GRP_PB),
                   "nr_sites": sum(1 for s in sites if s[1] == GRP_NR),
                   "nr_guards": sum(1 for g in guards if g[1] == GRP_NR)},
        "sites": [{"dom": d, "grp": g, "addr": a, "old": o.hex(), "new": n.hex(), "step": st}
                  for d, g, a, o, n, st in sites],
        "guards": [{"dom": d, "grp": g, "addr": a, "bytes": b.hex(), "step": st}
                   for d, g, a, b, st in guards],
    }
    (BUILD / "fx3_sites_manifest.json").write_text(json.dumps(summary, indent=2))

    print(f"OK  REC preserved: {n_rec_sites} sites / {n_rec_guards} guards")
    print(f"OK  +GRP_PB avdec32_v2: {len(av['code_sites'])} code + {len(av['data_sites'])} data sites, {len(av['data_guards'])} guards")
    print(f"OK  +GRP_NR nrvoff+nrsoff: {sum(1 for s in sites if s[1]==GRP_NR)} sites, "
          f"{sum(1 for g in guards if g[1]==GRP_NR)} code guards (BSS guards dropped)")
    print(f"--> {len(site_rows)} sites / {len(guard_rows)} guards / {len(pool)} B pool")


if __name__ == "__main__":
    main()
