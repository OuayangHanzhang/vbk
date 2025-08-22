#!/usr/bin/env bash

echo "[INFO] 重连恢复功能测试"

# 清理旧的进程和文件
pkill -f vblk-server 2>/dev/null || true
sleep 0.5
rm -f /tmp/vblk.sock /tmp/test_reconnect_*.bin .vblk_token_* vblk-*.disk 2>/dev/null || true

ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
if [ -x "$ROOT/build/vblk-server" ]; then BIN="$ROOT/build"; else BIN="$ROOT"; fi
SERVER="$BIN/vblk-server"
CLI_PERSIST="$BIN/vblk-cli-persist"

echo "[INFO] 启动服务器 ($SERVER)"
"$SERVER" &
SERVER_PID=$!
sleep 1

# 创建测试数据
echo "测试数据内容" > /tmp/test_reconnect_input.bin
# 确保512字节对齐
dd if=/dev/zero of=/tmp/test_reconnect_data.bin bs=512 count=2 2>/dev/null
echo "1234567890abcdef" | dd of=/tmp/test_reconnect_data.bin bs=1 count=16 conv=notrunc 2>/dev/null

echo "[INFO] 第一次连接：创建设备并写入数据"
timeout 15 bash -c "echo -e 'create 恢复测试 268435456 16\\nstart 恢复测试\\nuse 恢复测试\\nwrite /tmp/test_reconnect_data.bin 0\\nstatus\\nquit' | $CLI_PERSIST" || echo "第一次连接超时"

echo "[INFO] 第二次连接：使用重连功能并读取数据"
timeout 15 bash -c "echo -e 'reconnect 恢复测试\\nread /tmp/test_reconnect_output.bin 0 1024\\nstatus\\nquit' | $CLI_PERSIST" || echo "第二次连接超时"

echo "[INFO] 验证数据一致性"
if cmp /tmp/test_reconnect_data.bin /tmp/test_reconnect_output.bin; then
    echo "[SUCCESS] 重连恢复测试通过 - 数据完全一致"
else
    echo "[FAIL] 重连恢复测试失败 - 数据不一致"
fi

echo "[INFO] 清理测试"
timeout 10 bash -c "echo -e 'delete 恢复测试\\nquit' | $CLI_PERSIST" || echo "清理超时"

# 清理进程
kill $SERVER_PID 2>/dev/null || true
wait $SERVER_PID 2>/dev/null || true

echo "[INFO] 重连恢复测试完成"
