#!/bin/sh
# Cross-build the static SDL 1.2 add-on libraries (zlib, libpng, libjpeg,
# FreeType, libogg, libvorbis, SDL_image, SDL_ttf, SDL_gfx, SDL_mixer). SDL 1.2 itself must already be
# installed into $PREFIX. Resumable: finished steps are skipped.
#
# usage: scripts/build-sdl-libs.sh [step...]     (no argument: all steps)
# env:   HOST    toolchain triplet        (arm-linux-gnueabi)
#        DEPS    work directory           (<repo>/_deps)
#        DL      tarball cache            ($DEPS/dl)
#        PREFIX  install directory        ($DEPS/$HOST/prefix)
#        JOBS    parallel make jobs       (nproc)
#        CFLAGS  compiler flags           (ARM1176, softfp)
set -eu

REPO=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
HOST=${HOST:-arm-linux-gnueabi}
DEPS=${DEPS:-$REPO/_deps}
DL=${DL:-$DEPS/dl}
PREFIX=${PREFIX:-$DEPS/$HOST/prefix}
SRC=$DEPS/$HOST/src
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 2)}

ZLIB_V=1.3.1
PNG_V=1.6.43
JPEG_V=9e
FT_V=2.13.2
IMG_V=1.2.12
TTF_V=2.0.11
GFX_V=2.0.26
OGG_V=1.3.5
VORBIS_V=1.3.7
MIX_V=1.2.12

ALL="zlib png jpeg freetype sdlimage sdlttf sdlgfx ogg vorbis sdlmixer"

die() { echo "error: $*" >&2; exit 1; }

for t in gcc ar ranlib strip; do
	command -v "$HOST-$t" >/dev/null || die "$HOST-$t not found in PATH"
done
for t in make tar xz; do
	command -v "$t" >/dev/null || die "$t not found"
done
[ -x "$PREFIX/bin/sdl-config" ] ||
	die "no $PREFIX/bin/sdl-config: build SDL 1.2 with --prefix=$PREFIX first"

mkdir -p "$DL" "$SRC" "$PREFIX/include/SDL" "$PREFIX/lib"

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
find_aux() {
	for f in /usr/share/misc/"$1" /usr/share/automake-*/"$1"; do
		if [ -f "$f" ]; then echo "$f"; return 0; fi
	done
	return 0
}
CFG_SUB=$(find_aux config.sub)
CFG_GUESS=$(find_aux config.guess)

download() { # URL OUTPUT
	if command -v curl >/dev/null; then
		curl -fL --retry 3 -o "$2" "$1"
	elif command -v wget >/dev/null; then
		wget -O "$2" "$1"
	else
		die "need curl or wget"
	fi
}

# fetch FILE URL...   skipped if $DL/FILE exists (you can also drop it there)
fetch() {
	f=$1; shift
	[ -s "$DL/$f" ] && return 0
	for u in "$@"; do
		echo "download $f from $u"
		if download "$u" "$DL/$f.part"; then
			mv "$DL/$f.part" "$DL/$f"
			return 0
		fi
	done
	rm -f "$DL/$f.part"
	die "could not download $f: put it in $DL and rerun"
}

# unpack FILE DIR   extract once and cd into it. An existing tree is reused;
# delete $SRC/DIR to start over.
unpack() {
	if [ ! -d "$SRC/$2" ]; then
		rm -rf "$SRC/.tmp"
		mkdir -p "$SRC/.tmp"
		tar --no-same-owner -C "$SRC/.tmp" -xf "$DL/$1"
		[ -z "$CFG_SUB" ] || find "$SRC/.tmp" -name config.sub -exec cp "$CFG_SUB" {} \;
		[ -z "$CFG_GUESS" ] || find "$SRC/.tmp" -name config.guess -exec cp "$CFG_GUESS" {} \;
		mv "$SRC/.tmp/$2" "$SRC/$2"
		rm -rf "$SRC/.tmp"
	fi
	cd "$SRC/$2"
}

# conf ARGS...   run ./configure once per tree
conf() {
	[ -e .configured ] && return 0
	./configure "$@"
	touch .configured
}

# autotools build of a static library
conf_cross() {
	conf --host="$HOST" --prefix="$PREFIX" --disable-shared --enable-static "$@"
}

# SDL add-ons: build only the library, install it by hand (skips old demos)
sdl_addon() { # LIB HEADERS...
	lib=$1; shift
	make -j"$JOBS" "lib$lib.la"
	cp ".libs/lib$lib.a" "$PREFIX/lib/"
	cp "$@" "$PREFIX/include/SDL/"
}

b_zlib() {
	f=zlib-$ZLIB_V.tar.xz
	fetch $f https://github.com/madler/zlib/releases/download/v$ZLIB_V/$f
	unpack $f zlib-$ZLIB_V
	# zlib's configure is not autotools: no --host
	export CHOST="$HOST"
	conf --prefix="$PREFIX" --static
	make -j"$JOBS"
	make install
}

b_png() {
	f=libpng-$PNG_V.tar.xz
	fetch $f https://downloads.sourceforge.net/project/libpng/libpng16/$PNG_V/$f
	unpack $f libpng-$PNG_V
	conf_cross --enable-arm-neon=no
	make -j"$JOBS" LDFLAGS="$LT_STATIC"
	make install LDFLAGS="$LT_STATIC"
}

b_jpeg() {
	f=jpegsrc.v$JPEG_V.tar.gz
	fetch $f https://www.ijg.org/files/$f
	unpack $f jpeg-$JPEG_V
	conf_cross
	make -j"$JOBS" LDFLAGS="$LT_STATIC"
	make install LDFLAGS="$LT_STATIC"
}

b_freetype() {
	f=freetype-$FT_V.tar.xz
	fetch $f https://download.savannah.gnu.org/releases/freetype/$f
	unpack $f freetype-$FT_V
	# SDL_ttf 2.0.x finds FreeType through freetype-config
	conf_cross --enable-freetype-config --with-zlib=yes --with-bzip2=no \
		--with-png=no --with-harfbuzz=no --with-brotli=no
	make -j"$JOBS" CCexe=gcc CC_BUILD=gcc
	make install CCexe=gcc CC_BUILD=gcc
}

b_sdlimage() {
	f=SDL_image-$IMG_V.tar.gz
	fetch $f https://www.libsdl.org/projects/SDL_image/release/$f
	unpack $f SDL_image-$IMG_V
	export CFLAGS="$CFLAGS -Wno-error=incompatible-pointer-types"
	conf_cross --with-sdl-prefix="$PREFIX" --disable-sdltest \
		--disable-png-shared --disable-jpg-shared --disable-tif --disable-webp
	sdl_addon SDL_image SDL_image.h
}

b_sdlttf() {
	f=SDL_ttf-$TTF_V.tar.gz
	fetch $f https://www.libsdl.org/projects/SDL_ttf/release/$f
	unpack $f SDL_ttf-$TTF_V
	CPPFLAGS="$CPPFLAGS -I$PREFIX/include/freetype2"
	conf_cross --with-sdl-prefix="$PREFIX" --with-freetype-prefix="$PREFIX" \
		--disable-sdltest
	sdl_addon SDL_ttf SDL_ttf.h
}

b_sdlgfx() {
	f=SDL_gfx-$GFX_V.tar.gz
	fetch $f https://www.ferzkopp.net/Software/SDL_gfx-2.0/$f \
		https://sourceforge.net/projects/sdlgfx/files/$f/download
	unpack $f SDL_gfx-$GFX_V
	conf_cross --with-sdl-prefix="$PREFIX" --disable-sdltest --disable-mmx
	sdl_addon SDL_gfx SDL_*.h
}

b_ogg() {
	f=libogg-$OGG_V.tar.xz
	# downloads.xiph.org has had an invalid certificate: the mirrors come first, fetch tries each
	fetch $f https://ftp.osuosl.org/pub/xiph/releases/ogg/$f \
		https://github.com/xiph/ogg/releases/download/v$OGG_V/$f \
		https://downloads.xiph.org/releases/ogg/$f
	unpack $f libogg-$OGG_V
	conf_cross
	make -j"$JOBS"
	make install
}

b_vorbis() {
	f=libvorbis-$VORBIS_V.tar.xz
	fetch $f https://ftp.osuosl.org/pub/xiph/releases/vorbis/$f \
		https://github.com/xiph/vorbis/releases/download/v$VORBIS_V/$f \
		https://downloads.xiph.org/releases/vorbis/$f
	unpack $f libvorbis-$VORBIS_V
	conf_cross --with-ogg="$PREFIX" --disable-oggtest --disable-docs --disable-examples
	make -j"$JOBS"
	make install
}

# SDL_mixer: wav + ogg (vorbis, linked statically); every other format off (SuperTux: wav sounds,
# ogg music). The SDL audio backend (ALSA) is SDL's own, nothing to do here
b_sdlmixer() {
	f=SDL_mixer-$MIX_V.tar.gz
	fetch $f https://www.libsdl.org/projects/SDL_mixer/release/$f
	unpack $f SDL_mixer-$MIX_V
	export CFLAGS="$CFLAGS -Wno-error=incompatible-pointer-types"
	export LIBS="-lvorbisfile -lvorbis -logg -lm" 
	conf_cross --with-sdl-prefix="$PREFIX" --disable-sdltest \
		--enable-music-ogg --disable-music-ogg-shared \
		--disable-music-mod --disable-music-midi --disable-music-timidity-midi \
		--disable-music-native-midi --disable-music-native-midi-gpl \
		--disable-music-flac --disable-music-mp3 --disable-music-mp3-mad-gpl \
		--disable-music-fluidsynth --disable-music-cmd
	# SDL_mixer's Makefile builds into build/ (target build/libSDL_mixer.la), not libSDL_mixer.la
	mkdir -p build
	make -j"$JOBS" build/libSDL_mixer.la
	cp build/.libs/libSDL_mixer.a "$PREFIX/lib/"
	cp SDL_mixer.h "$PREFIX/include/SDL/"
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

echo
echo "installed into $PREFIX"
echo "link order: -lSDL_mixer -lvorbisfile -lvorbis -logg -lSDL_image -lSDL_ttf -lSDL_gfx -lfreetype -lpng -ljpeg -lz -lm \$($PREFIX/bin/sdl-config --static-libs)"
