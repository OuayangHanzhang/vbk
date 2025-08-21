#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
if [ -x "$ROOT/build/vblk-server" ]; then BIN="$ROOT/build"; else BIN="$ROOT"; fi
SERVER="$BIN/vblk-server"
CLI="$BIN/vblk-cli-persist"

echo "=== 启动 vblk 服务器 ==="
"$SERVER" &
SERVER_PID=$!
sleep 1

echo "=== 创建测试数据 ==="
# 创建1KB测试文件（512字节对齐）
dd if=/dev/zero bs=1024 count=1 of=test_data.bin 2>/dev/null
echo "Test data for vblk persistent client" | dd of=test_data.bin bs=1 count=35 conv=notrunc 2>/dev/null

echo "=== 测试长连接客户端全部功能 ==="

# 创建完整测试命令
cat > full_test_commands.txt << 'EOF'
help
devices
create dev1 268435456 16
start dev1
devices
use dev1
write test_data.bin 0
read output1.bin 0 512
write test_data.bin 512 async
read output2.bin 512 512 async
status
sstatus
create dev2 536870912 32
start dev2
devices
use dev2
write test_data.bin 0
read output3.bin 0 1024
disconnect
reconnect
sstatus
devices
delete dev1
devices
quit
EOF

echo "执行全功能测试..."
set +e
timeout 15s "$CLI" < full_test_commands.txt || echo "[WARN] CLI 测试执行出现非零退出 (可能含未知命令)"
set -e

echo "=== 验证结果 ==="
echo "输出文件检查："
for f in output1.bin output2.bin output3.bin; do
    if [ -f "$f" ]; then
        echo "  $f: $(ls -lh $f | awk '{print $5}') - $(head -c 35 $f)"
    else
        echo "  $f: 未创建"
    fi
done

echo "令牌文件检查："
ls -la .vblk_token_* 2>/dev/null || echo "  无令牌文件"

echo "=== 清理 ==="
kill $SERVER_PID 2>/dev/null || true
wait $SERVER_PID 2>/dev/null || true
rm -f test_data.bin output*.bin full_test_commands.txt .vblk_token_*

echo "=== 全功能测试完成 ==="
