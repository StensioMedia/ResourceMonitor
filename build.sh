#!/usr/bin/env bash
# Builds ResourceMonitor.exe and the installer.
# Needs: mingw-w64 (x86_64-w64-mingw32-gcc, windres) and NSIS (makensis).
#   Debian/Ubuntu/WSL:  sudo apt install gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64 nsis
#   Windows (Git Bash): winget install BrechtSanders.WinLibs.POSIX.MSVCRT NSIS.NSIS, with mingw64\bin and NSIS on PATH
# Usage: ./build.sh [version]        e.g. ./build.sh 1.0.0
#        RM_DIAG=1 ./build.sh       writes diagnos.txt next to the exe (troubleshooting)
set -euo pipefail
cd "$(dirname "$0")"
VERSION="${1:-$(cat VERSION)}"
mkdir -p dist build

EXTRA=""
[ "${RM_DIAG:-0}" = "1" ] && EXTRA="-DRM_DIAG"

# WinLibs (mingw-w64 för Windows, körs i Git Bash) har bara "windres" utan prefix.
WINDRES=x86_64-w64-mingw32-windres
command -v "$WINDRES" >/dev/null 2>&1 || WINDRES=windres

# GCC länkar in en egen default-manifest.o. I WinLibs är den märkt som engelsk i stället för språkneutral, så länkaren
# kan inte slå ihop den med vår app.manifest ("multiple non-default manifests") och exe-filen får två manifest.
# En tom default-manifest.o som hittas först (-B) gör att bara vår används. Ofarligt med Debians mingw-w64.
mkdir -p build/nomanifest
echo "" | x86_64-w64-mingw32-gcc -x c -c - -o build/nomanifest/default-manifest.o

( cd src && "$WINDRES" res.rc -O coff -o ../build/res.o )
x86_64-w64-mingw32-gcc -B build/nomanifest/ -std=c11 -O2 -s -municode -mwindows -Wall -Wextra $EXTRA \
  src/main.c src/sample.c src/gpu.c src/temp.c src/net.c src/autostart.c \
  src/draw.c src/detail.c src/util.c build/res.o -o dist/ResourceMonitor.exe \
  -ltaskschd -lwtsapi32 -lshlwapi -lshell32 -lpdh -lole32 -loleaut32 -lwbemuuid -luuid -liphlpapi -ldwmapi -ladvapi32 -lws2_32 -ldnsapi -static

( cd installer && makensis -V2 -DVERSION="$VERSION" ResourceMonitor.nsi )

if [[ "${RM_ARCH_TEST:-0}" == 1 ]]; then
  x86_64-w64-mingw32-gcc -B build/nomanifest/ -std=c11 -O2 -municode -Wall -Wextra \
    tests/architecture.c src/util.c build/res.o -o build/architecture.exe \
    -ltaskschd -lwtsapi32 -lshlwapi -lshell32 -lpdh -lole32 -loleaut32 -lwbemuuid -luuid -liphlpapi -ldwmapi -ladvapi32 -lws2_32 -ldnsapi -lgdi32 -static
fi

if [[ "${RM_TESTS:-0}" == 1 ]]; then
  x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -static \
    tests/util_tests.c src/util.c -o build/util_tests.exe
fi

ls -la dist/
