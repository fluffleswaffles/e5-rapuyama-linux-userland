#!/bin/sh
# Cross-build static alsa-lib and alsa-utils (aplay, amixer, speaker-test) for the E5.
# Run scripts/fetch-alsa.sh first. Resumable: finished steps are skipped.
#
# usage: scripts/build-alsa.sh [step...]     (no argument: all steps)   steps: alsalib alsautils
# env:   HOST    toolchain triplet        (arm-linux-gnueabi)
#        DEPS    work directory           (<repo>/_deps)
#        PREFIX  install directory        ($DEPS/$HOST/prefix)
#        ALSA_V  version (as fetched)     (1.2.12)
#        JOBS    parallel make jobs       (nproc)
#        CFLAGS  compiler flags           (ARM1176, softfp)
# Result: $PREFIX/bin/{aplay,amixer,speaker-test}, $PREFIX/lib/libasound.a, $PREFIX/share/alsa/
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
HOST=${HOST:-arm-linux-gnueabi}
DEPS=${DEPS:-$REPO/_deps}
PREFIX=${PREFIX:-$DEPS/$HOST/prefix}
ALSA_V=${ALSA_V:-1.2.12}
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}
BUILD=$DEPS/$HOST/build

ALL="alsalib alsautils"

die() { echo "error: $*" >&2; exit 1; }

for t in gcc ar ranlib strip; do
	command -v "$HOST-$t" >/dev/null || die "$HOST-$t not found in PATH"
done
command -v make >/dev/null || die "make not found"
for d in alsa-lib alsa-utils; do
	[ -d "$DEPS/$d-$ALSA_V" ] || die "no $DEPS/$d-$ALSA_V: run scripts/fetch-alsa.sh first"
done

mkdir -p "$PREFIX/lib" "$BUILD"

export PATH="$PREFIX/bin:$PATH"
export CC="$HOST-gcc" AR="$HOST-ar" RANLIB="$HOST-ranlib" STRIP="$HOST-strip"
export CFLAGS="${CFLAGS:--Os -march=armv6zk -mtune=arm1176jzf-s -mfpu=vfp -mfloat-abi=softfp}"
export CPPFLAGS="-I$PREFIX/include"
export LDFLAGS="-static -L$PREFIX/lib"
# never pick up the build machine's libraries
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"

# libtool drops a plain -static when linking programs; it needs -all-static.
# Given to make only: configure's tests do not understand it.
LT_STATIC="-all-static -L$PREFIX/lib"

# newer config.sub/config.guess for old tarballs, if the system has them
for f in config.sub config.guess; do
	for p in /usr/share/misc/$f /usr/share/automake-*/$f; do
		if [ -f "$p" ]; then
			find "$DEPS/alsa-lib-$ALSA_V" "$DEPS/alsa-utils-$ALSA_V" -name "$f" -exec cp "$p" {} \;
			break
		fi
	done
done

# the static library reads its configuration at run time: the files are installed into
# $PREFIX/share/alsa (alsa.conf and what it includes). Point the programs at it with
#   ALSA_CONFIG_PATH=<where you put it>/share/alsa/alsa.conf
b_alsalib() {
	mkdir -p "$BUILD/alsa-lib"
	cd "$BUILD/alsa-lib"
	if [ ! -e .configured ]; then
		"$DEPS/alsa-lib-$ALSA_V/configure" --host="$HOST" --prefix="$PREFIX" \
			--disable-shared --enable-static --disable-python --disable-topology \
			--disable-alisp --without-debug
		touch .configured
	fi
	# ucm stays ON: alsa-utils' configure always defines HAVE_ALSA_USE_CASE (alsactl/init_ucm.c
	# calls snd_use_case_mgr_open), so the library must have it. A static link only pulls in
	# what is used. The first parallel build of alsa-lib can lose a race: retry once, serially
	make -j"$JOBS" || make
	make install
}

b_alsautils() {
	mkdir -p "$BUILD/alsa-utils"
	cd "$BUILD/alsa-utils"
	if [ ! -e .configured ]; then
		"$DEPS/alsa-utils-$ALSA_V/configure" --host="$HOST" --prefix="$PREFIX" \
			--with-alsa-prefix="$PREFIX/lib" --with-alsa-inc-prefix="$PREFIX/include" \
			--disable-nls --disable-alsamixer --disable-alsaconf --disable-bat \
			--disable-alsaloop --disable-topology --disable-xmlto --disable-rst2man \
			--disable-alsatest --with-udev-rules-dir=no \
			--with-systemdsystemunitdir=no
		touch .configured
	fi
	make -j"$JOBS" LDFLAGS="$LT_STATIC" || make LDFLAGS="$LT_STATIC"
	make install LDFLAGS="$LT_STATIC"
	$HOST-strip "$PREFIX/bin/aplay" "$PREFIX/bin/amixer" "$PREFIX/bin/speaker-test" 2>/dev/null || true
}

steps=${*:-$ALL}
for s in $steps; do
	case " $ALL " in
		*" $s "*) ;;
		*) die "unknown step '$s' (steps: $ALL)" ;;
	esac
done

for s in $steps; do
	if [ -e "$PREFIX/.built-$s" ]; then
		echo "== $s: done already"
		continue
	fi
	echo "== $s"
	# subshell: cd and variable changes stay inside the step
	( "b_$s" )
	touch "$PREFIX/.built-$s"
done

# programs play into the snd-aloop card (e72-audiod reads its other end). The loopback hands both
# ends the same format, and e72-audiod captures S16_LE 48000 Hz stereo, so the plug converts
# everything (u8, mono, 8000 Hz ...) to exactly that. Playing straight to hw:Loopback,0,0 only
# works with a 48000 Hz S16 stereo file
cat > "$PREFIX/share/alsa/asound-e5.conf" <<'CONF'
pcm.!default {
	type plug
	slave {
		pcm "hw:Loopback,0,0"
		format S16_LE
		rate 48000
		channels 2
	}
}
ctl.!default {
	type hw
	card Loopback
}
CONF

echo
echo "installed into $PREFIX"
echo "binaries: $PREFIX/bin/aplay  amixer  speaker-test"
echo "on the phone: copy them and $PREFIX/share/alsa/ (alsa.conf, alsa.conf.d, pcm, cards, ...), then"
echo "  ALSA_CONFIG_PATH=<dir>/share/alsa/alsa.conf  aplay -D hw:Loopback,0,0 x.wav   (48000 Hz S16 stereo files only)"
echo "  any file (needs asound-e5.conf at /etc/asound.conf, copy it there at boot): aplay x.wav"
echo "for apps: SDL 1.2 needs --enable-alsa --disable-alsa-shared; link with: -lasound -lm -lpthread -ldl"
