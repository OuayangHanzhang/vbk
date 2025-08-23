#!/usr/bin/env bash
# 多设备并发断线重连测试（单阶段稳定版）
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

cleanup(){ pkill -9 -f vblk-server 2>/dev/null || true; rm -f "$SOCK" 2>/dev/null || true; rm -f vblk-*.disk .vblk_token_* tmp_mr_* 2>/dev/null || true; }
trap cleanup EXIT
cleanup

info "启动服务器: $SERVER"
"$SERVER" > /tmp/vblk_server_mr.log 2>&1 &
SRV_PID=$!
for i in $(seq 1 30); do [ -S "$SOCK" ] && break; sleep 0.1; done
[ -S "$SOCK" ] || { tail -n 100 /tmp/vblk_server_mr.log || true; fail "服务器套接字未就绪"; }

run_cli(){ local out=$1; shift; timeout 20s "$CLI" >"$out" 2>&1 <<EOF
$(printf "%s\n" "$@")
quit
EOF
}

client_init_rw(){
  local name=$1
  head -c 65536 /dev/urandom > tmp_mr_${name}.bin
  run_cli tmp_mr_${name}.log \
    "create ${name} 268435456 16" \
    "start ${name}" \
    "use ${name}" \
    "write tmp_mr_${name}.bin 0" \
    "read tmp_mr_${name}.out 0 65536"
  grep -q '"ok":true' tmp_mr_${name}.log || { sed -n '1,200p' tmp_mr_${name}.log; fail "${name} 初始化失败"; }
  cmp tmp_mr_${name}.bin tmp_mr_${name}.out || { sed -n '1,200p' tmp_mr_${name}.log; fail "${name} 首次写读不一致"; }
}

info "并发创建设备并写读校验 (devA/devB/devC)"
client_init_rw devA & PA=$!
client_init_rw devB & PB=$!
client_init_rw devC & PC=$!
wait $PA $PB $PC

# 等待 token 文件生成
for i in $(seq 1 50); do [ -f .vblk_token_devA ] && [ -f .vblk_token_devB ] && [ -f .vblk_token_devC ] && break; sleep 0.1; done
[ -f .vblk_token_devA ] && [ -f .vblk_token_devB ] && [ -f .vblk_token_devC ] || fail "token 文件未全部生成"

reconn_read_verify(){
  local name=$1
  run_cli tmp_mr_${name}_reconn.log \
    "reconnect ${name}" \
    "read tmp_mr_${name}.re 0 65536"
  grep -q '"ok":true' tmp_mr_${name}_reconn.log || { sed -n '1,200p' tmp_mr_${name}_reconn.log; fail "${name} 重连未成功"; }
  cmp tmp_mr_${name}.bin tmp_mr_${name}.re || { sed -n '1,200p' tmp_mr_${name}_reconn.log; fail "${name} 重连后数据不一致"; }
}

info "并发断线重连并读回校验"
reconn_read_verify devA & RA=$!
reconn_read_verify devB & RB=$!
reconn_read_verify devC & RC=$!
wait $RA $RB $RC

# 追加一轮重连后写读（串行，降低干扰）
info "重连后追加写读验证(devA)"
head -c 65536 /dev/urandom > tmp_mr_devA2.bin
run_cli tmp_mr_devA2.log \
  "reconnect devA" \
  "write tmp_mr_devA2.bin 0" \
  "read tmp_mr_devA2.out 0 65536"
cmp tmp_mr_devA2.bin tmp_mr_devA2.out || { sed -n '1,200p' tmp_mr_devA2.log; fail "devA 重连后写读不一致"; }

info "删除设备"
run_cli tmp_mr_delA.log "delete devA" || true
run_cli tmp_mr_delB.log "delete devB" || true
run_cli tmp_mr_delC.log "delete devC" || true

pass "多设备并发断线重连测试通过"

# 结束服务器
kill $SRV_PID 2>/dev/null || true
wait $SRV_PID 2>/dev/null || true
