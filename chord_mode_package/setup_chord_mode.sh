#!/usr/bin/env bash
# ============================================================
# setup_chord_mode.sh
#
# Clones monome/ansible (with submodules) and applies the
# "chord" grid mode patch on top of it. Run this once inside
# a fresh GitHub Codespace.
#
# Usage:
#   bash setup_chord_mode.sh
#
# After it finishes you'll have:
#   ./ansible/            -- full firmware source tree, patched
#   ./ansible/src/ansible_chord.c / .h   -- the new mode
#
# Then see BUILD.md in this same folder for how to compile.
# ============================================================

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$HERE/ansible"

if [ -d "$REPO_DIR" ]; then
  echo "ansible/ already exists -- skipping clone (delete it first if you want a clean re-clone)"
else
  echo "==> cloning monome/ansible"
  git clone https://github.com/monome/ansible.git "$REPO_DIR"
fi

cd "$REPO_DIR"

echo "==> initializing submodules (libavr32, unity)"
git submodule update --init --recursive

echo "==> applying main repo patch (chord mode wiring)"
if git apply --check "$HERE/ansible_chord_main.patch" 2>/dev/null; then
  git apply "$HERE/ansible_chord_main.patch"
  echo "    applied cleanly."
else
  echo "    patch did not apply cleanly against current upstream -- trying 3-way merge"
  git apply --3way "$HERE/ansible_chord_main.patch" || {
    echo "    !! patch failed. upstream ansible/ may have changed since this patch was made."
    echo "    !! you can still copy ansible_chord.c / ansible_chord.h in by hand -- see BUILD.md"
  }
fi

echo "==> applying libavr32 submodule patch (II_CHORD_ADDR)"
cd libavr32
if git apply --check "$HERE/libavr32_changes.patch" 2>/dev/null; then
  git apply "$HERE/libavr32_changes.patch"
  echo "    applied cleanly."
else
  git apply --3way "$HERE/libavr32_changes.patch" || {
    echo "    !! libavr32 patch failed -- add '#define II_CHORD_ADDR 0x2F' to libavr32/src/ii.h by hand"
  }
fi
cd ..

# in case the patch didn't add the new files for some reason (e.g. patch
# failed above), make sure they're in place from the raw copies too
cp -n "$HERE/ansible_chord.c" src/ansible_chord.c 2>/dev/null || true
cp -n "$HERE/ansible_chord.h" src/ansible_chord.h 2>/dev/null || true

echo ""
echo "==> done."
echo "    repo is ready at: $REPO_DIR"
echo "    next: see BUILD.md for toolchain setup + compiling"
