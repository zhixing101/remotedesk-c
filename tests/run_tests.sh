#!/bin/sh
# Linux 上的端到端测试：配对服务器 + 被控端 + 控制端三个进程，走真实 UDP。
set -e
cd "$(dirname "$0")/.."
mkdir -p build
CORE="src/util.c src/crypto.c src/media.c src/engine.c third_party/monocypher.c third_party/ikcp.c"
cc -O2 -Isrc -Ithird_party -o build/rdtest tests/rdtest.c tests/plat_test.c $CORE -lpthread
cc -O2 -o build/rd-server server/rendezvous.c
./build/rd-server -p 31116 > /dev/null & SRV=$!
RD_SECS=12 ./build/rdtest host 127.0.0.1:31116 31118 testpass9 > build/host.log & HOST=$!
sleep 1.5
ID=$(grep -o "\[id\] [0-9]*" build/host.log | awk '{print $2}')
fail=0
./build/rdtest view 127.0.0.1:31116 "$ID" testpass9 | grep -q "RESULT OK" && echo "PASS 设备码 P2P 连接" || { echo "FAIL 设备码连接"; fail=1; }
./build/rdtest view - 127.0.0.1:31118 testpass9 | grep -q "RESULT OK" && echo "PASS IP 直连" || { echo "FAIL IP 直连"; fail=1; }
./build/rdtest view - 127.0.0.1:31118 wrongpass | grep -q "密码错误" && echo "PASS 错误密码被拒绝" || { echo "FAIL 错误密码"; fail=1; }
RD_TEST_LOSS=20 ./build/rdtest view 127.0.0.1:31116 "$ID" testpass9 | grep -q "RESULT OK" && echo "PASS 20% 丢包" || { echo "FAIL 丢包"; fail=1; }
wait $HOST
grep -q "keys=" build/host.log && grep inject build/host.log
kill $SRV
exit $fail
