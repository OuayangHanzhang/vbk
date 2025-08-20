#!/usr/bin/env bash
set -e
cd "$(dirname "$0")/.."

echo "=== 清理 vblk 项目临时文件 ==="

# 删除设备文件
echo "删除设备文件..."
rm -f vblk-*.disk
rm -f *.disk

# 删除token文件
echo "删除令牌文件..."
rm -f .vblk_token_*

# 删除测试文件和数据
echo "删除测试文件..."
rm -f test_*.sh
rm -f test_*.dat
rm -f test_*.bin
rm -f *.dat
rm -f data*.bin
rm -f output*.bin
rm -f out*.bin
rm -f file*.bin
rm -f tmp_*.bin tmp_*.txt tmp_*.json
rm -f r.bin blk512.bin
rm -f vblk-cli-persist.old

# 删除调试和日志文件
rm -f cli_dbg*.log cli_err.log dbg.log server.pid

# 删除socket文件
echo "删除socket文件..."
rm -f /tmp/vblk.sock

# 删除data目录（如果为空）
if [ -d "data" ]; then
    rm -f data/*
    rmdir data 2>/dev/null && echo "删除空的data目录" || echo "data目录非空，保留"
fi

# 删除tests目录中的临时文件
if [ -d "tests" ]; then
    echo "清理tests目录..."
    rm -f tests/*.tmp
    rm -f tests/*.log
    rm -f tests/test_*
fi

echo "=== 清理完成 ==="
echo "保留的文件："
echo "  - 源代码 (src/)"
echo "  - 编译后的二进制文件 (vblk-server, vblk-cli-persist, vblk-cli-short)"
echo "  - 项目文档 (README.md, Makefile)"
echo "  - 核心测试脚本 (scripts/test_multi.sh)"
