#!/bin/bash
# Build poller_compare.exe against a Windows kernel tree with MinGW-w64.
# Works natively in an MSYS2 shell and as a cross build on Linux.
#
# Usage: build_windows.sh <output.exe> [kernel_win directory]
#
# Environment:
#   WIN_CC, WIN_CXX  compilers (MSYS2: gcc/g++,
#                    otherwise x86_64-w64-mingw32-gcc/g++)
#   WIN_SYSROOT      prefix whose include/ and lib/ have OpenSSL
#                    (MSYS2: $MINGW_PREFIX,
#                    otherwise /usr/x86_64-w64-mingw32/sys-root/mingw)

set -eu
DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$DIR/../.." && pwd)
EXE=$1
K=$(cd "${2:-$ROOT/src/kernel_win}" && pwd)

if [ -n "${MSYSTEM:-}" ]; then
	CC=${WIN_CC:-gcc}
	CXX=${WIN_CXX:-g++}
	SYSROOT=${WIN_SYSROOT:-$MINGW_PREFIX}
else
	CC=${WIN_CC:-x86_64-w64-mingw32-gcc}
	CXX=${WIN_CXX:-x86_64-w64-mingw32-g++}
	SYSROOT=${WIN_SYSROOT:-/usr/x86_64-w64-mingw32/sys-root/mingw}
fi

OBJ=$(mktemp -d)
trap 'rm -rf "$OBJ"' EXIT
CFLAGS="-D_WIN32_WINNT=0x0601 -O2 -g -I$K -I$K/win_include -I$SYSROOT/include"

for f in poller mpoller rbtree pthread_sync; do
	$CC $CFLAGS -std=gnu90 -c "$K/$f.c" -o "$OBJ/$f.o"
done

$CXX $CFLAGS -std=gnu++11 -Wall -c "$DIR/poller_compare.cc" -o "$OBJ/poller_compare.o"

# A cross sysroot may only have static OpenSSL.
SSL="-lssl -lcrypto"
if [ -z "${MSYSTEM:-}" ] && [ -f "$SYSROOT/lib/libssl.a" ]; then
	SSL="$SYSROOT/lib/libssl.a $SYSROOT/lib/libcrypto.a"
	if [ -f "$SYSROOT/lib/libz.a" ] || [ -f "$SYSROOT/lib/libz.dll.a" ]; then
		SSL="$SSL -lz"
	fi
fi

mkdir -p "$(dirname "$EXE")"
$CXX -static-libgcc -static-libstdc++ -o "$EXE" "$OBJ"/*.o -L"$SYSROOT/lib" $SSL \
	-lws2_32 -lmswsock -lbcrypt -lcrypt32 -lgdi32 -luser32 -ladvapi32

if [ -f "$SYSROOT/bin/zlib1.dll" ] && [ -z "${MSYSTEM:-}" ]; then
	cp "$SYSROOT/bin/zlib1.dll" "$(dirname "$EXE")/"
fi
