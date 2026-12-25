#!/bin/sh
# Copy the ALSA tools and config built by build-alsa.sh into the staged card folder.
#   system/bin/{aplay,amixer,speaker-test}
#   system/share/alsa/   alsa.conf + what it includes + asound-e5.conf
# usage: scripts/stage-alsa.sh [STAGE_DIR]     (default <repo>/out/e5linux-userland)
# env:   HOST PREFIX (as build-alsa.sh)
# Called by make-sdcard.sh before it makes the zip. Without a build, it only warns.
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
HOST=${HOST:-arm-linux-gnueabi}
PREFIX=${PREFIX:-$REPO/_deps/$HOST/prefix}
STAGE=${1:-$REPO/out/e5linux-userland}

if [ ! -x "$PREFIX/bin/aplay" ] || [ ! -f "$PREFIX/share/alsa/alsa.conf" ]; then
	echo "warning: no ALSA build in $PREFIX (scripts/fetch-alsa.sh, scripts/build-alsa.sh): left out" >&2
	exit 0
fi

mkdir -p "$STAGE/system/bin" "$STAGE/system/share"
for t in aplay amixer speaker-test; do
	[ -x "$PREFIX/bin/$t" ] && cp "$PREFIX/bin/$t" "$STAGE/system/bin/$t"
done
rm -rf "$STAGE/system/share/alsa"
mkdir -p "$STAGE/system/share/alsa"
# -L: the card is FAT32, no symlinks there
cp -RL "$PREFIX/share/alsa/." "$STAGE/system/share/alsa/"
[ -f "$STAGE/system/share/alsa/asound-e5.conf" ] ||
	{ echo "error: asound-e5.conf missing in $PREFIX/share/alsa (run scripts/build-alsa.sh alsautils again)" >&2; exit 1; }
echo "ALSA staged into $STAGE/system (bin: aplay amixer speaker-test; share/alsa)"
