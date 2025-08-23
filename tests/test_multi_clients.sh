#!/usr/bin/env bash
# 多客户端并发测试脚本
# 目标：验证服务端可同时管理多个客户端连接与多个设备，且无竞态/崩溃
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
SERVER=./build/vblk-server
CLI=./build/vblk-cli-persist
SOCK=/tmp/vblk.sock
RED="\033[31m"; GRN="\033[32m"; YEL="\033[33m"; RST="\033[0m"
pass(){ echo -e "${GRN}[PASS]${RST} $1"; }
fail(){ echo -e "${RED}[FAIL]${RST} $1"; exit 1; }
info(){ echo -e "${YEL}[INFO]${RST} $1"; }

cleanup(){ pkill -9 -f vblk-server 2>/dev/null || true; rm -f vblk-*.disk tmp_mc_*.bin tmp_mc_*.out .vblk_token_* >/dev/null 2>&1 || true; rm -f "$SOCK" 2>/dev/null || true; }
trap cleanup EXIT
cleanup

# 启动服务器
info "启动服务器: $SERVER"
$SERVER >/tmp/vblk_server_multi.log 2>&1 &
SERVER_PID=$!
# 等待套接字就绪
for i in $(seq 1 20); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || { echo "server socket not ready"; kill $SERVER_PID 2>/dev/null || true; exit 1; }

# 简易 CLI runner (长连接 CLI)，每个调用独立进程，内部自处理连接
run_cli(){ local out=$1; shift; timeout 15s "$CLI" >"$out" 2>&1 <<EOF
$(printf "%s\n" "$@")
quit
EOF
}

# 客户端工作：创建设备 -> 启动 -> 写入 -> 读取 -> 校验
client_work(){
  local name=$1
  local idx=$2
  local infile=tmp_mc_${name}.bin
  local outfile=tmp_mc_${name}.out
  head -c 65536 /dev/urandom > "$infile"
  run_cli tmp_mc_${name}.log \
    "create ${name} 268435456 16" \
    "start ${name}" \
    "use ${name}" \
    "write ${infile} 0" \
    "status" \
    "read ${outfile} 0 65536"
  if ! grep -q '"ok":true' tmp_mc_${name}.log; then
    echo "--- ${name} log ---"; sed -n '1,160p' tmp_mc_${name}.log; echo "---------------------"
    fail "${name} create/start 未成功"
  fi
  cmp "$infile" "$outfile" || { echo "--- ${name} log ---"; sed -n '1,160p' tmp_mc_${name}.log; echo "---------------------"; fail "${name} 数据不一致"; }
}

# 仅 status 轮询的轻量客户端 (并发压力)
client_status_spam(){ local rounds=$1; for i in $(seq 1 "$rounds"); do timeout 8s "$CLI" >/dev/null 2>&1 <<EOF
status
quit
EOF
sleep 0.05; done; }

info "并发创建三个设备并进行读写校验"
client_work devA 1 & PID_A=$!
client_work devB 2 & PID_B=$!
client_work devC 3 & PID_C=$!

info "并发 status 压力 (2 个客户端 * 40 次)"
client_status_spam 40 & PID_S1=$!
client_status_spam 40 & PID_S2=$!

# 等待创建设备与初次读写完成，确保 token 已生成
wait $PID_A $PID_B $PID_C
# 等待 status 干扰结束（不影响 token，但便于收敛）
wait $PID_S1 $PID_S2

# 保障 token 文件存在再进行重连
for i in $(seq 1 50); do [ -f .vblk_token_devA ] && break; sleep 0.1; done
[ -f .vblk_token_devA ] || { echo "未找到 .vblk_token_devA，重连前置条件失败"; exit 1; }

# 断线重连路径验证（对其中一个设备）
info "验证断线重连 + 再次读写"
run_cli tmp_mc_reconn.log \
  "reconnect devA" \
  "write tmp_mc_devA.bin 0" \
  "read tmp_mc_devA.out 0 65536" 
cmp tmp_mc_devA.bin tmp_mc_devA.out || { sed -n '1,200p' tmp_mc_reconn.log; fail "重连后数据不一致"; }

# 清理设备
info "删除设备"
run_cli tmp_mc_delA.log "delete devA" || true
run_cli tmp_mc_delB.log "delete devB" || true
run_cli tmp_mc_delC.log "delete devC" || true

pass "多客户端并发测试通过"

# 停止服务器
kill $SERVER_PID 2>/dev/null || true
wait $SERVER_PID 2>/dev/null || true
