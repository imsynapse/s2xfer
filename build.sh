#!/bin/sh
# Builds s2xfer.nro and the host test server (s2xfer-host).
# devkitPro's Makefiles break on paths containing spaces, so the Switch build
# runs in a space-free staging copy and the .nro is copied back here.
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
STAGE="${TMPDIR:-/tmp}/s2xfer-build"
mkdir -p "$STAGE"
rsync -a --delete "$HERE/source" "$STAGE/"
cp "$HERE/Makefile" "$STAGE/"
[ -f "$HERE/icon.jpg" ] && cp "$HERE/icon.jpg" "$STAGE/"
make -C "$STAGE" "$@"
if [ $# -eq 0 ]; then
  cp "$STAGE/s2xfer.nro" "$HERE/"
  (cd "$HERE" && make host)
  ls -l "$HERE/s2xfer.nro" "$HERE/s2xfer-host"
fi
