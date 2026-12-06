#!/bin/bash
# FX3A 2.02 - PERMANENT install (flash). Reboots to Normal; hold C1 ~1.5s = Normal <-> Open Gate.
cd "$(dirname "$0")" || exit 1
HERE="$PWD"
close() { echo; read -r -p "Press Return to close. "; exit "${1:-0}"; }
find_kit() {
  local c
  for c in "$FX3_KIT_DIR" \
           "$HERE/fx3-open-gate-test" "$HERE/fx3-open-gate-test-main" \
           "$HERE/../fx3-open-gate-test" "$HERE/../fx3-open-gate-test-main"; do
    [ -n "$c" ] && [ -x "$c/macos/.venv/bin/python" ] && { echo "$c"; return 0; }
  done
  return 1
}
KIT="$(find_kit)" || { echo "USB kit not found. Set FX3_KIT_DIR=/path/to/fx3-open-gate-test and run the kit's macos/setup.command once."; close 1; }
PY="$KIT/macos/.venv/bin/python"
DEPLOY="$HERE/deploy_permanent/run_deploy_fx3a.py"
PRIVATE="$KIT/windows/camera_private"
OUT="$HERE/deploy_permanent/out"
[ -f "$DEPLOY" ] || { echo "Deploy script not found: $DEPLOY"; close 1; }
run() { sudo /bin/bash -c 'trap : INT; export FX3_KIT_DIR="$1"; private="$2"; out="$3"; shift 3; "$@"; status=$?
  for d in "$private" "$out"; do [ -d "$d" ] && chown -R "$SUDO_UID:$SUDO_GID" "$d"; done; exit $status' \
  _ "$KIT" "$PRIVATE" "$OUT" "$PY" -I -B "$DEPLOY" "$@" --firmware 2.02; }
echo "PERMANENT INSTALL. Run ram_test.command first. Uninstall is always available."
echo "To proceed, type exactly:  FLASH FX3A"
read -r -p "> " CONFIRM
[ "$CONFIRM" = "FLASH FX3A" ] || { echo "Not confirmed - nothing written."; close 1; }
echo ">>> Camera CONNECTED and NOT in Movie mode. macOS will ask for your password."
run install --go
close $?
