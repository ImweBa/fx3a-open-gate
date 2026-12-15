#!/bin/bash
# One-time setup: download the companion USB kit next to this project and build its Python environment,
# so the only thing you ever need to download is THIS project.
#
# The USB kit is the separate upstream project ArcaneLantern/fx3-open-gate-test (GPLv3). It is NOT
# redistributed inside this repo: this script fetches it from its official source and runs its own
# setup. It writes NOTHING to your camera. Re-running it updates the kit and rebuilds the environment.
cd "$(dirname "$0")" || exit 1
HERE="$PWD"
KIT="$HERE/fx3-open-gate-test-main"
REPO="https://github.com/ArcaneLantern/fx3-open-gate-test"
ZIP="https://codeload.github.com/ArcaneLantern/fx3-open-gate-test/zip/refs/heads/main"
close() { echo; read -r -p "Press Return to close. "; exit "${1:-0}"; }

echo "This downloads the USB kit ($REPO)"
echo "next to this project and builds its Python environment. It writes nothing to your camera."
echo

# 1) Fetch the kit (or update an existing copy).
if [ -d "$KIT/.git" ]; then
  echo "Kit already present -- updating..."
  git -C "$KIT" pull --ff-only || echo "(couldn't update; using the existing copy)"
elif [ -d "$KIT" ]; then
  echo "Kit folder already present -- using it as is."
elif command -v git >/dev/null 2>&1; then
  echo "Downloading the kit with git..."
  git clone --depth 1 "$REPO" "$KIT" || { echo "git clone failed (check your internet connection)."; close 1; }
else
  echo "Downloading the kit (zip)..."
  TMPZIP="$(mktemp -t fx3kit).zip"
  curl -fL "$ZIP" -o "$TMPZIP" || { echo "Download failed (check your internet connection)."; close 1; }
  unzip -q "$TMPZIP" -d "$HERE" || { echo "Unzip failed."; rm -f "$TMPZIP"; close 1; }
  rm -f "$TMPZIP"
fi

[ -f "$KIT/macos/setup.command" ] || { echo "Kit looks incomplete (no macos/setup.command at $KIT). Delete that folder and run this again."; close 1; }

# 2) Build the kit's venv using its own canonical setup. Feed it /dev/null so its trailing
#    "Press Return" prompt returns immediately when run non-interactively.
echo
echo "Building the kit's Python environment (this can take a minute)..."
bash "$KIT/macos/setup.command" < /dev/null
rc=$?

# 3) Verify.
if [ "$rc" -eq 0 ] && [ -x "$KIT/macos/.venv/bin/python" ]; then
  echo
  echo "Done. Kit set up at:"
  echo "  $KIT"
  echo "You can now run compat_check.command (and install / uninstall / status / ram_test)."
  close 0
else
  echo
  echo "Setup did not complete. The kit needs Python 3.9 or later."
  echo "Install the Xcode Command Line Tools (run: xcode-select --install) or Python from python.org, then run this again."
  close 1
fi
