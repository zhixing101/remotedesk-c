#!/bin/sh
# 在 Linux / macOS / WSL 上交叉编译 Windows 版并生成安装程序。
# 需要：mingw-w64（Ubuntu: apt install mingw-w64 nsis；macOS: brew install mingw-w64 makensis）
# 生成 32 位程序：32 位和 64 位的 Windows 7/8/10/11 都能运行。
set -e
cd "$(dirname "$0")"
VERSION=2.0.0
CC=${CC:-i686-w64-mingw32-gcc}
WINDRES=${WINDRES:-i686-w64-mingw32-windres}
mkdir -p build/win dist
$WINDRES -I res res/remotedesk.rc -O coff -o build/win/res.o
$CC -O2 -s -municode -mwindows -DUNICODE -D_UNICODE -Wall -Wno-unused-parameter -Wno-format \
  -Isrc -Ithird_party -o build/win/RemoteDesk.exe \
  src/ui_win.c src/plat_win.c src/util.c src/crypto.c src/media.c src/engine.c \
  third_party/monocypher.c third_party/ikcp.c build/win/res.o \
  -static -lws2_32 -ladvapi32 -lcomctl32 -lshell32 -limm32 -lgdi32 -luser32
cp build/win/RemoteDesk.exe "dist/RemoteDesk-$VERSION-win-portable.exe"
makensis -V2 -DVERSION=$VERSION installer/remotedesk.nsi
echo "完成：dist/RemoteDesk-Setup-$VERSION.exe（安装版）和 dist/RemoteDesk-$VERSION-win-portable.exe（免安装）"
