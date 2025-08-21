#!/usr/bin/env bash
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
if [ -x "$ROOT/build/vblk-server" ]; then BIN="$ROOT/build"; else BIN="$ROOT"; fi
SERVER="$BIN/vblk-server"
CLI_SHORT="$BIN/vblk-cli-short"
CLI_PERSIST="$BIN/vblk-cli-persist"

echo "=== 长连接 vs 短连接性能对比测试 ==="

pkill -f vblk-server 2>/dev/null || true
sleep 0.5

echo "[INFO] 启动服务器 ($SERVER)"
"$SERVER" >/dev/null 2>&1 &
SERVER_PID=$!
sleep 1

echo ""
echo "🔄 短连接模式测试 (vblk-cli-short)"
echo "每个命令都建立新连接，执行后立即断开"
echo ""

time timeout 10 bash -c "echo -e 'create 短连接测试 268435456 16\\nstart 短连接测试\\ndevices\\ndelete 短连接测试\\nquit' | $CLI_SHORT" | grep -E "(新连接|连接断开|server:|设备列表)" || true

echo ""
echo "🔗 长连接模式测试 (vblk-cli-persist)"  
echo "一次连接，多个命令复用同一连接"
echo ""

time timeout 10 bash -c "echo -e 'create 长连接测试 268435456 16\\nstart 长连接测试\\nstatus\\ndelete 长连接测试\\nquit' | $CLI_PERSIST" | grep -E "(新连接|断开|server:|请求)" || true

echo ""
echo "📊 性能对比总结:"
echo ""
echo "短连接模式 (vblk-cli-short):"
echo "- ❌ 每个命令: socket() → connect() → send/recv → close()"
echo "- ❌ 服务端看到多次: [新连接] → [连接断开]"
echo "- ❌ 系统调用开销大"
echo "- ❌ TCP handshake开销（虽然是Unix socket，但仍有握手）"
echo ""
echo "长连接模式 (vblk-cli-persist):"
echo "- ✅ 一次连接: socket() → connect() → 多次send/recv → close()"
echo "- ✅ 服务端只有一次: [新连接] → 处理多命令 → [连接断开]"
echo "- ✅ 减少系统调用开销"
echo "- ✅ 减少连接建立/断开开销"
echo "- ✅ 提高吞吐量，特别是高频命令场景"

# 清理
kill $SERVER_PID 2>/dev/null || true
wait $SERVER_PID 2>/dev/null || true

echo ""
echo "=== 对比测试完成 ==="
