#!/bin/sh
# 在 macOS 上构建 RemoteDesk.app 和 .dmg 安装包。
# 需要：Xcode 命令行工具（终端执行 xcode-select --install）。支持 macOS 10.13 及以上，Intel 和 Apple 芯片通用。
set -e
cd "$(dirname "$0")"
VERSION=2.0.0
APP=build/mac/RemoteDesk.app
rm -rf build/mac && mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources" dist

ARCHS="-arch x86_64 -arch arm64"
if ! echo 'int main(void){return 0;}' | clang $ARCHS -x c - -o build/mac/archtest 2>/dev/null; then
  echo "当前 SDK 不支持通用二进制，只构建本机架构"
  ARCHS=""
fi

echo "==> 编译"
clang $ARCHS -mmacosx-version-min=10.13 -O2 -fobjc-arc -Wall -Wno-deprecated-declarations -Wno-unused-parameter \
  -Isrc -Ithird_party -o "$APP/Contents/MacOS/RemoteDesk" \
  mac/main.m src/plat_mac.c src/util.c src/crypto.c src/media.c src/engine.c \
  third_party/monocypher.c third_party/ikcp.c \
  -framework Cocoa -framework ApplicationServices

cp mac/Info.plist "$APP/Contents/Info.plist"
cp res/remotedesk.icns "$APP/Contents/Resources/RemoteDesk.icns"
printf 'APPL????' > "$APP/Contents/PkgInfo"

echo "==> 签名（临时签名，未公证）"
codesign --force --deep --sign - "$APP"

echo "==> 生成 DMG"
rm -rf build/mac/dmg && mkdir -p build/mac/dmg
cp -R "$APP" build/mac/dmg/
ln -s /Applications build/mac/dmg/Applications
cp README.txt "build/mac/dmg/使用说明.txt" 2>/dev/null || true
hdiutil create -volname "RemoteDesk" -srcfolder build/mac/dmg -ov -format UDZO "dist/RemoteDesk-$VERSION-mac.dmg"
echo "完成：dist/RemoteDesk-$VERSION-mac.dmg"
