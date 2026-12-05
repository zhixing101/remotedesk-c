#!/bin/sh
# 编译配对服务器（Linux / macOS / 任意 POSIX 系统）
set -e
cd "$(dirname "$0")"
mkdir -p dist
cc -O2 -Wall -o dist/rd-server-linux-x64 server/rendezvous.c
echo "完成：dist/rd-server-linux-x64    运行：./dist/rd-server-linux-x64 -p 21116（云服务器安全组放行 UDP 21116）"
