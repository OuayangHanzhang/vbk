#!/usr/bin/env bash
# 全量边界/异常测试（干净重写）
set -euo pipefail
ROOT=$(cd "$(dirname "$0")/.."; pwd)
cd "$ROOT"
SERVER=./build/vblk-server
CLI=./build/vblk-cli-persist
RED="\033[31m"; GRN="\033[32m"; YEL="\033[33m"; RST="\033[0m"
pass(){ echo -e "${GRN}[PASS]${RST} $1"; }
fail(){ echo -e "${RED}[FAIL]${RST} $1"; exit 1; }
info(){ echo -e "${YEL}[INFO]${RST} $1"; }

cleanup(){ pkill -9 -f vblk-server 2>/dev/null || true; rm -f vblk-*.disk out*.bin out_big.bin tail.bin oob.bin back_66560.bin tmp_*.bin tmp_*.txt .vblk_token_* >/dev/null 2>&1 || true; }
trap cleanup EXIT
cleanup

start_server(){ $SERVER >/dev/null 2>&1 & sleep 1.5; }
start_server

# helper: run CLI with commands (each arg a line)
run_cli(){ local out=$1; shift; timeout 8s $CLI >"$out" 2>&1 <<EOF
$(printf "%s\n" "$@")
quit
EOF
}

EXPECT_FAIL_JSON(){ grep -q '"ok":false' "$1" || grep -qi '无效\|失败\|invalid' "$1" || return 1; }

###############################################################################
# 1. 队列深度边界
info "队列深度: 最小2"
run_cli tmp_qd_min.txt "create qdmin 268435456 2"
grep -q '"ok":true' tmp_qd_min.txt || fail "最小队列未成功"

info "队列深度: 非2幂(3)"
run_cli tmp_qd_bad3.txt "create qd3 268435456 3"
EXPECT_FAIL_JSON tmp_qd_bad3.txt || fail "非2幂未拒绝"

info "队列深度: 超过最大(1024)"
run_cli tmp_qd_1024.txt "create qdX 268435456 1024"
EXPECT_FAIL_JSON tmp_qd_1024.txt || fail "超最大未拒绝"

info "队列深度: 合法最大(512)"
run_cli tmp_qd_512.txt "create qd512 268435456 512"
grep -q '"ok":true' tmp_qd_512.txt || fail "最大合法队列未成功"

###############################################################################
# 2. 设备尺寸边界
info "设备尺寸: 过小"
run_cli tmp_sz_small.txt "create szsmall 134217728 16"
EXPECT_FAIL_JSON tmp_sz_small.txt || fail "过小未拒绝"

info "设备尺寸: 非512对齐"
run_cli tmp_sz_unalign.txt "create szunalign 268435457 16"
EXPECT_FAIL_JSON tmp_sz_unalign.txt || fail "非对齐未拒绝"

info "设备尺寸: 合法256MB"
set -x
run_cli tmp_sz_ok.txt "create szok 268435456 16" "start szok"
set +x
if ! grep -q '"ok":true' tmp_sz_ok.txt; then
	echo '--- create/start 输出 ---'; sed -n '1,120p' tmp_sz_ok.txt; echo '----------------'; fail "szok 创建或启动失败"; fi
if [ ! -f .vblk_token_szok ]; then fail "未生成 token 文件"; fi

###############################################################################
# 准备对齐测试文件
info "生成 64K 文件"
head -c 65536 /dev/urandom > tmp_64k.bin

###############################################################################
# 3. IO 参数边界 (设备 szok 已存在并启动)
info "偏移未对齐 write"
run_cli tmp_unaligned_off.txt "reconnect szok" "write tmp_64k.bin 1"
grep -qi '偏移量和文件大小必须512字节对齐' tmp_unaligned_off.txt || grep -qi '错误：偏移量和文件大小必须512字节对齐' tmp_unaligned_off.txt || { echo '---- 输出诊断 (未对齐写) ----'; sed -n '1,120p' tmp_unaligned_off.txt; echo '-----------------------------'; fail "未对齐偏移未报错"; }

info "长度未对齐 read"
run_cli tmp_unaligned_len.txt "reconnect szok" "read out.bin 0 513"
grep -qi '偏移量和长度必须512字节对齐' tmp_unaligned_len.txt || fail "未对齐长度未报错"

info "正常64K write/read"
run_cli tmp_64k_rw.txt "reconnect szok" "write tmp_64k.bin 0" "read out.bin 0 65536"
grep -c '请求完成' tmp_64k_rw.txt | grep -q '[2-9]' || fail "64K 同步完成数不足"
if ! cmp -s tmp_64k.bin out.bin; then echo '--- 64K 写读输出 ---'; sed -n '1,160p' tmp_64k_rw.txt; echo '--- hexdump diff (前64字节) ---'; (hexdump -C tmp_64k.bin | head -n 5; hexdump -C out.bin | head -n 5) 2>/dev/null; echo '----------------'; fail "64K 数据不一致"; fi

info "长度>64K 自动拆分 read (在写入后进行)"
run_cli tmp_over64k.txt "reconnect szok" "read out_big.bin 0 131072"
grep -c '请求完成' tmp_over64k.txt | grep -q '[2-9]' || { echo '--- 超过64K读取输出 ---'; sed -n '1,160p' tmp_over64k.txt; echo '----------------'; fail "大于64K未拆分/完成数不足"; }

info "尾部 64K 读取"
P256=$((256*1024*1024)); OFF=$((P256-65536))
run_cli tmp_tail.txt "reconnect szok" "read tail.bin $OFF 65536"
grep -qi '请求完成' tmp_tail.txt || fail "尾部读取失败"

info "越界 (offset==size) 读取应返回0长度"
run_cli tmp_oob.txt "reconnect szok" "read oob.bin $P256 512"
grep -qi '长度=0' tmp_oob.txt || grep -qi '请求完成' tmp_oob.txt || fail "越界未完成"

###############################################################################
# 4. 多分片 64K+512
info "多分片 66560 写读"
head -c 66560 /dev/urandom > tmp_66560.bin
run_cli tmp_66560.txt "reconnect szok" "write tmp_66560.bin 0" "read back_66560.bin 0 66560"
grep -c '请求完成' tmp_66560.txt | grep -q '[2-9]' || fail "多分片完成数不足"
cmp tmp_66560.bin back_66560.bin || fail "多分片数据不一致"

###############################################################################
# 5. 异步洪水 20 * 4K 写 (只验证不崩)
info "异步洪水 20*4K 写"
head -c 4096 /dev/urandom > tmp_4k.bin
writes=()
for i in $(seq 0 19); do
	writes+=("write tmp_4k.bin $((i*4096)) async")
done
# 单次重连 + 20 次 async 写，随后多次 status 触发 poll
run_cli tmp_flood.txt \
	"reconnect szok" \
	"${writes[@]}" \
	status status status status status status status status status status
grep -E -c '(请求完成|异步完成)' tmp_flood.txt | grep -q '[1-9][0-9]*' || { echo '--- 洪水输出 ---'; sed -n '1,240p' tmp_flood.txt; echo '----------------'; fail "洪水无完成"; }

###############################################################################
# 6. 断线重连 (需 token)
info "断线重连"
run_cli tmp_reconn.txt "reconnect szok" "disconnect" "reconnect szok"
grep -c '已连接' tmp_reconn.txt | grep -q '[2-9]' || fail "重连次数不足"

###############################################################################
# 7. 删除保护
info "删除空闲设备 todel"
run_cli tmp_todel.txt "create todel 268435456 16" "delete todel"
grep -q '"ok":true' tmp_todel.txt || fail "空闲删除失败"

info "删除可能忙设备 busydev"
run_cli tmp_busy.txt "create busydev 268435456 16" "start busydev" "delete busydev"
( grep -qi 'busy' tmp_busy.txt || grep -qi '"ok":true' tmp_busy.txt ) || fail "忙删未返回 busy/ok"

###############################################################################
# 8. token 多次重连
info "多次重连 szok"
run_cli tmp_token.txt "reconnect szok" "reconnect szok" "reconnect szok"
# 匹配 '重连成功' 或 '已连接'
RCNT=$(grep -c '重连成功' tmp_token.txt || true)
LCNT=$(grep -c '已连接' tmp_token.txt || true)
TOTAL=$((RCNT+LCNT))
if [ $TOTAL -lt 2 ]; then
	echo '--- 多次重连输出 ---'; sed -n '1,160p' tmp_token.txt; echo '----------------'; fail "多次重连不足";
fi

###############################################################################
# 9. 非法命令
info "非法命令 foobar"
run_cli tmp_badcmd.txt "foobar"
grep -qi '未知命令' tmp_badcmd.txt || fail "非法命令未提示"

###############################################################################
# 10. 末尾+溢出截断 (最后512再读1024)
info "末尾+溢出截断"
LAST512=$((P256-512))
run_cli tmp_tail_over.txt "reconnect szok" "read trunc.bin $LAST512 1024"
grep -qi '请求完成' tmp_tail_over.txt || fail "截断读取未完成"

pass "全部边界用例通过"
