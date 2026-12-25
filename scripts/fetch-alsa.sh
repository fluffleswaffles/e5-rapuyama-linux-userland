#!/bin/sh
# Get the ALSA sources (alsa-lib, alsa-utils) into <repo>/_deps (build-alsa.sh builds them).
# usage: scripts/fetch-alsa.sh
#        ALSA_V=x.y.z scripts/fetch-alsa.sh
# Existing tarballs in $DL are used as is (no download); delete an unpacked tree to unpack again.
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
ALSA_V=${ALSA_V:-1.2.12}
DEPS=${DEPS:-$REPO/_deps}
DL=${DL:-$DEPS/dl}
BASE=https://www.alsa-project.org/files/pub

die() { echo "error: $*" >&2; exit 1; }

download() { # URL OUTPUT
	if command -v curl >/dev/null; then
		curl -fL --retry 3 -o "$2" "$1"
	elif command -v wget >/dev/null; then
		wget -O "$2" "$1"
	else
		die "need curl or wget"
	fi
}

# get NAME SUBDIR     alsa-lib lib / alsa-utils utils
get() {
	name=$1-$ALSA_V
	f=$name.tar.bz2
	dest=$DEPS/$name
	if [ -d "$dest" ]; then
		echo "$dest exists (delete it to unpack again)"
		return 0
	fi
	mkdir -p "$DL"
	if [ ! -s "$DL/$f" ]; then
		echo "download $f"
		download "$BASE/$2/$f" "$DL/$f.part" || die "could not download $f: put it in $DL and rerun"
		mv "$DL/$f.part" "$DL/$f"
	fi
	# unpack in a temporary directory: DEST appears only when complete
	rm -rf "$dest.tmp"
	mkdir -p "$dest.tmp"
	tar --no-same-owner -xjf "$DL/$f" -C "$dest.tmp" --strip-components=1
	mv "$dest.tmp" "$dest"
	echo "$name ready in $dest"
}

command -v bzip2 >/dev/null || die "bzip2 not found (the tarballs are .tar.bz2)"
get alsa-lib lib
get alsa-utils utils
