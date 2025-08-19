#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
SOCK=/tmp/vblk.sock
SERVER=./vblk-server
CLI=./vblk-cli

cleanup() {
  rm -f test_input.bin test_out.bin test_cmp.bin || true
  [[ -f server.pid ]] && kill $(cat server.pid) 2>/dev/null || true
  rm -f server.pid
}
trap cleanup EXIT

# 1. 启动 server
$SERVER & echo $! > server.pid
sleep 0.5

# 2. 生成输入文件 (256K 随机) 并对齐填充
head -c 262144 /dev/urandom > test_input.bin
# 3. 创建设备 depth=32 size=268435456 (256MB)
./vblk-client '{"cmd":"create","name":"devt","size":268435456,"queue_depth":32}' | tee /dev/stderr
./vblk-client '{"cmd":"start","name":"devt"}' | tee /dev/stderr

# 4. 写入 (同步) 并读取校验
$CLI <<EOF >/dev/null
reconnect devt
write test_input.bin 0
read test_out.bin 0 262144
quit
EOF

# 等待落盘
sync
cmp test_input.bin test_out.bin && echo "BASIC VERIFY OK" || { echo "BASIC VERIFY FAIL"; exit 1; }

# 5. 异步单块 64K 测试
head -c 65536 /dev/urandom > test_async.bin
$CLI <<'EOF' >/dev/null
reconnect devt
write test_async.bin 0
read test_cmp.bin 0 65536
status
status
quit
EOF
sleep 5
cmp test_async.bin test_cmp.bin && echo "ASYNC VERIFY OK" || { echo "ASYNC VERIFY FAIL"; exit 1; }

echo "ALL TESTS PASSED"

# 6. 大文件多分片异步读测试 (256K)
head -c 262144 /dev/urandom > test_big.bin
$CLI <<'EOF' >/dev/null
reconnect devt
write test_big.bin 0 async
read test_cmp_big.bin 0 262144
status
status
status
quit
EOF
sleep 2
cmp test_big.bin test_cmp_big.bin && echo "MULTI-CHUNK ASYNC VERIFY OK" || { echo "MULTI-CHUNK ASYNC VERIFY FAIL"; exit 1; }
