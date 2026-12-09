#!/usr/bin/env python3
"""Guarded USB service-mode runner for FX3A 2.02 permanent open-gate install, uninstall, and status.
Thin fork of the FX3 7.02 run_deploy.py: selects the kit's FX3A target via FX.set_target_firmware("2.02")
(-> MODEL=ILME-FX3A, BUILD=fx3a_202, c.EXPECTED_FIRMWARE="2.02"). DeviceInfo.xml is byte-identical.

Requires a local clone of ArcaneLantern/fx3-open-gate-test (with its Python USB venv) at:
  - $FX3_KIT_DIR, or
  - ../fx3-open-gate-test (sibling directory next to this repo).
"""
from __future__ import annotations
import argparse
import hashlib
import json
import os
import platform
import sys
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parent


def find_kit_tests() -> Path:
    env = os.environ.get("FX3_KIT_DIR")
    candidates = []
    if env:
        candidates.append(Path(env))
    candidates.extend([
        REPO.parent / "fx3-open-gate-test",
        REPO / "fx3-open-gate-test",
    ])
    for root in candidates:
        tests = root / "windows" / "tools" / "camera_tests"
        if (tests / "CT6_memory_read_check" / "fx3_run.py").is_file():
            return tests
    raise SystemExit(
        "Could not locate ArcaneLantern/fx3-open-gate-test (windows/tools/camera_tests/CT6_memory_read_check/fx3_run.py).\n"
        "Clone it beside this repo or set FX3_KIT_DIR=/path/to/fx3-open-gate-test"
    )


KIT = find_kit_tests()
CT6 = KIT / "CT6_memory_read_check"
sys.path.insert(0, str(KIT / "CT1_usb_first_contact"))
sys.path.insert(0, str(CT6))
sys.path.insert(0, str(CT6 / "helper"))
sys.path.insert(0, str(CT6 / "helper_fx3"))

import ct1_common as c  # noqa: E402
import ct6_level1_run as R  # noqa: E402
import fx3_run as FX  # noqa: E402

FIRMWARE = "2.02"   # FX3A 2.02 by default; override with --firmware 7.02 for an FX3
INSTALL_LIB = HERE / "libJit_fx3_install.so"
INSTALL_SHA256 = "4bce913fca080f08efe7ca345741b987078720bf6609b085b46a8ca36963e301"
UNINSTALL_LIB = HERE / "libJit_fx3_uninstall.so"
UNINSTALL_SHA256 = "fec6bf8e4e23dbb25f9c17ced97c1175335b8ab5149fec144b3c81bbb9306409"
STATUS_LIB = HERE / "libJit_fx3_status.so"
STATUS_SHA256 = "13172ba3a0a4e20d622ff7af43645ae0bfd9e6a69ff14957a314afa46785e212"
RAMTEST_LIB = HERE / "libJit_fx3_ramtest.so"
RAMTEST_SHA256 = "047926d60f77a1c74aa88800a0871414d16e5f5c5703426f6aef7e475d0284a9"
PROBE_LIB = HERE / "libJit_fx3_probe.so"
PROBE_SHA256 = "f0f5f44cf6059f484cb376853907bca5f20191a6a2687973eb4159bbd9a51b9b"
COMPAT_LIB = HERE / "libJit_fx3_compat.so"
COMPAT_SHA256 = "5e1060ca6e8d3369b3c485555dc768d2d01207c70af3d1a6488f82309dfa5576"
RAMAPPLY_S1_SHA256 = "a7837118e29e3f25366c6428abf2534c76858465d149845d912887c51c3950d5"
RAMAPPLY_S2_SHA256 = "24700305249d1c6d8803ce02ad767480dd2c42ea894cd6ee73e97b1148416f8a"
RAMAPPLY_S3_SHA256 = "02e7649fe40d28dfeaa9ad397b2cfafaf0c004cf1032b4d2d4f70ffa06db8ad7"
RAMAPPLY_S4_SHA256 = "fe54353dd2134d6cc59452ec9ea1025a1ae72baa9d338204ebf9a45c6c2d6edf"
RAMAPPLY_S5_SHA256 = "e556e9ed7664527d491d5ebc31cf49ca134470b0008521f226b64c394858d803"
RAMAPPLY_LIBS = {s: (HERE / f"libJit_fx3_ramapply_s{s}.so",
                     {"1": RAMAPPLY_S1_SHA256, "2": RAMAPPLY_S2_SHA256, "3": RAMAPPLY_S3_SHA256,
                      "4": RAMAPPLY_S4_SHA256, "5": RAMAPPLY_S5_SHA256}[s])
                 for s in ("1", "2", "3", "4", "5")}
DEVINFO = CT6 / "helper_fx3" / "DeviceInfo.xml"
OUT_ROOT = HERE / "out"


def make_checker(mode: str):
    want_hdr = {
        "install": "readcheck 1 level 96",
        "uninstall": "readcheck 1 level 97",
        "status": "readcheck 1 level 95",
        "logo": "readcheck 1 level 95",
        "ramtest": "readcheck 1 level 94",
        "probe": "readcheck 1 level 93",
        "ramapply": "readcheck 1 level 92",
        "compat": "readcheck 1 level 91",
    }[mode]
    want_out = {
        "install": "OUTCOME: PERMANENT_INSTALL_DONE",
        "uninstall": "OUTCOME: PERMANENT_UNINSTALL_DONE",
        "status": "OUTCOME: STATUS_CHECK_DONE",
        "logo": "OUTCOME: LOGO_DONE",
        "ramtest": "OUTCOME: RAMTEST_LAUNCHED",
        "probe": "OUTCOME: PROBE_DONE",
        "ramapply": "OUTCOME: RAMAPPLY_DONE",
        "compat": "OUTCOME: COMPAT_DONE",
    }[mode]

    def check_result(data):
        text = data.decode("utf8", "replace")
        lines = text.split("\n")
        problems = [ln for ln in lines if ln.startswith("!!")]
        return {
            "bytes": len(data),
            "sha256": hashlib.sha256(data).hexdigest(),
            "header_ok": lines[0].startswith(want_hdr),
            "euid": "0",
            "sections": [ln for ln in lines if ln.startswith("== ")],
            "problems": len(problems),
            "complete": any(ln.startswith("== done") for ln in lines[-3:]),
            "done": want_out in text,
        }

    return check_result


def make_canned(mode: str):
    hdr = {
        "install": "readcheck 1 level 96",
        "uninstall": "readcheck 1 level 97",
        "status": "readcheck 1 level 95",
        "logo": "readcheck 1 level 95",
        "ramtest": "readcheck 1 level 94",
        "probe": "readcheck 1 level 93",
        "ramapply": "readcheck 1 level 92",
        "compat": "readcheck 1 level 91",
    }[mode]
    out = {
        "install": "OUTCOME: PERMANENT_INSTALL_DONE",
        "uninstall": "OUTCOME: PERMANENT_UNINSTALL_DONE (100% stock)",
        "status": "OUTCOME: STATUS_CHECK_DONE",
        "logo": "OUTCOME: LOGO_DONE",
        "ramtest": "OUTCOME: RAMTEST_LAUNCHED",
        "probe": "OUTCOME: PROBE_DONE",
        "ramapply": "OUTCOME: RAMAPPLY_DONE",
        "compat": "OUTCOME: COMPAT_DONE",
    }[mode]

    def run_helper(_data):
        text = f"{hdr}\neuid 0\n== FX3 7.02 Guarded Deploy ==\n{out}\n== done, bytes written before this line: 100\n"
        return text.encode(), "canned"

    return run_helper


_orig_make_sim = R.make_sim


def make_sim(lib, files=None, fault=None):
    sim = _orig_make_sim(lib, files, fault)
    if "/usr/share/pmbp/DeviceInfo.xml" not in (files or {}):
        sim.fs["/usr/share/pmbp/DeviceInfo.xml"] = DEVINFO.read_bytes()
    return sim


def latest_result_sha():
    candidates = []
    for root in (OUT_ROOT, KIT.parent.parent / "camera_private"):
        if root.is_dir():
            for folder in root.iterdir():
                if folder.is_dir() and folder.name.startswith("CT6_"):
                    mp = folder / "manifest.json"
                    if mp.is_file():
                        candidates.append((mp.stat().st_mtime, mp))
    for _, mp in sorted(candidates, reverse=True):
        try:
            man = json.loads(mp.read_text(encoding="utf8"))
            sha = man["results"]["ct6"]["result"]["sha256"]
            if sha:
                return sha
        except (OSError, KeyError, TypeError, ValueError):
            continue
    return None


class SlowReadInner:
    def __init__(self, inner, timeout_ms=20000):
        self._inner = inner
        self._timeout_ms = timeout_ms

    def read(self, length, ep=0, timeout=None):
        return self._inner.read(length, ep, self._timeout_ms if timeout is None else timeout)

    def __getattr__(self, name):
        return getattr(self._inner, name)


def configure(mode: str, logo_lib: Path | None = None, model: str = "5"):
    R.LEVEL = {"install": 196, "uninstall": 197, "status": 195, "logo": 195,
               "ramtest": 194, "probe": 193, "ramapply": 192, "compat": 191}[mode]
    R.DESIGN = f"fx3_permanent_{mode}" + (f"_s{model}" if mode == "ramapply" else "")
    if mode == "logo":
        if not logo_lib or not logo_lib.is_file():
            raise SystemExit(f"logo mode requires an existing --logo-lib file (got {logo_lib})")
        lsha = hashlib.sha256(logo_lib.read_bytes()).hexdigest()
        R.LIB = logo_lib
        R.LIB_SHA256 = lsha
        R.KNOWN_LIBS = {
            INSTALL_SHA256: "fx3_permanent_install",
            UNINSTALL_SHA256: "fx3_permanent_uninstall",
            STATUS_SHA256: "fx3_permanent_status",
            lsha: "fx3_permanent_logo",
        }
    elif mode == "ramapply":
        R.LIB, R.LIB_SHA256 = RAMAPPLY_LIBS[model]
        R.KNOWN_LIBS = {sha: f"fx3_ramapply_s{s}"
                        for s, (_lib, sha) in RAMAPPLY_LIBS.items()}
    else:
        R.LIB = {"install": INSTALL_LIB, "uninstall": UNINSTALL_LIB, "status": STATUS_LIB,
                 "ramtest": RAMTEST_LIB, "probe": PROBE_LIB, "compat": COMPAT_LIB}[mode]
        R.LIB_SHA256 = {"install": INSTALL_SHA256, "uninstall": UNINSTALL_SHA256, "status": STATUS_SHA256,
                        "ramtest": RAMTEST_SHA256, "probe": PROBE_SHA256, "compat": COMPAT_SHA256}[mode]
        R.KNOWN_LIBS = {
            INSTALL_SHA256: "fx3_permanent_install",
            UNINSTALL_SHA256: "fx3_permanent_uninstall",
            STATUS_SHA256: "fx3_permanent_status",
            RAMTEST_SHA256: "fx3_ramtest",
            PROBE_SHA256: "fx3_probe",
            COMPAT_SHA256: "fx3_compat",
        }
    R.check_result = make_checker(mode)
    R.known_answer = FX.known_answer
    R.run_helper = make_canned(mode)
    R.make_sim = make_sim
    FX.set_target_firmware(FIRMWARE)   # sets MODEL, BUILD, and c.EXPECTED_FIRMWARE for this camera
    OUT_ROOT.mkdir(parents=True, exist_ok=True)
    c.PRIVATE_ROOT = OUT_ROOT
    return R.library()


def selftest(mode: str, lib: bytes):
    W, D = "SET_FILE2", "FILE_DELETE2"
    s, sim, stopped = R.simulate(lib, R.body_run)
    assert not stopped and not sim.unexpected and R.sent(s).count(W) == 1 and R.sent(s).count(D) == 1
    assert "/tmp/jiritsu/libJit.so" not in sim.fs and sim.loads == 1
    assert s.results["ct6"]["result"]["header_ok"] and s.results["ct6"]["result"]["done"]
    assert len(R.refusals(lib)) == 15
    print(f"PASS  simulated FX3 {mode} + 15/15 USB safety refusals passed")


def main():
    global FIRMWARE
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=("install", "uninstall", "status", "logo", "ramtest", "probe", "ramapply", "compat"))
    ap.add_argument("--model", "--step", dest="model", choices=("1", "2", "3", "4", "5"), default="5",
                    help="ramapply step limit: 5=full faithful apply L5..I19 (default); "
                         "1=L5 2=+L16 3=+L19 4=+S16 to isolate a destabilising step")
    ap.add_argument("--logo-lib", type=Path, default=None)
    ap.add_argument("--selftest", action="store_true")
    ap.add_argument("--go", action="store_true")
    ap.add_argument("--firmware", default=FIRMWARE, choices=FX.FIRMWARES,
                    help="Firmware shown in the camera menu (2.02=FX3A, 7.02=FX3)")
    a = ap.parse_args()
    FIRMWARE = a.firmware
    lib = configure(a.mode, a.logo_lib, a.model)
    selftest(a.mode, lib)
    if a.selftest or not a.go:
        return
    R.CLEAR_SHA = latest_result_sha()
    import ct1_stage2_service as service

    tag = f"fx3_permanent_{a.mode}" + (f"_s{a.model}" if a.mode == "ramapply" else "")
    with c.Session(tag, test="CT6") as session:
        session.results.update(
            firmware_shown_on_camera=FIRMWARE,
            model=FX.MODEL,
            which=tag,
            library_sha256=R.LIB_SHA256,
            pc={"platform": platform.platform(), "python": sys.version.split()[0]},
        )
        inner = SlowReadInner(service.connect(session), timeout_ms=20000)
        try:
            R.service_session(session, inner, lambda cam: R.body_run(session, cam, lib), lib)
        finally:
            time.sleep(2)
            out = session.results.get("ct6", {})
            print("Done. On camera after:", out.get("library_on_camera_after"))
            print("Saved to:", session.dir)
            for cand in (session.dir / "readcheck_result.txt", session.dir / "result.txt"):
                if cand.is_file():
                    txt = cand.read_text(encoding="utf8", errors="replace")
                    (OUT_ROOT / f"latest_{tag.replace('fx3_permanent_', '')}_result.txt").write_text(txt, encoding="utf8")
                    print(f"\n=== FX3 PERMANENT {a.mode.upper()} REPORT ===")
                    print(txt)
                    break


if __name__ == "__main__":
    main()
