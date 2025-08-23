# vblk 虚拟块设备系统 (轻量学习/演示版)

一个基于 Unix Domain Socket + 共享内存 (memfd + vring) 的用户态虚拟块设备原型，聚焦于：

- 设备生命周期：create / start / delete
- 共享内存 vring 队列：desc / avail / used 交互
- 同步 & 异步块读写（自动拆分聚合 ≤64KB/req）
- 多设备会话与 token 重连恢复（used 指针同步 + 描述符重置）
- 多客户端并发：每连接独立线程处理，设备表全局互斥保护
- 客户端自适应节流（基于忙等动态调整并发）
- 简洁 JSON 行协议（行分隔；兼容无换行且以 '}' 结尾的输入）
- CMake 构建 / 测试脚本 / 可选打包

---
## 目录结构

```
src/
  common/           公共协议、工具与 vring 辅助
  server/           服务器：监听/解析、设备、worker、FD 发送
  client/           长连接客户端（持久连接、异步读写日志）
scripts/            清理脚本
tests/              集成/边界/并发测试脚本
CMakeLists.txt      CMake 构建入口
```

主要二进制：

| 可执行文件 | 角色 | 特点 |
|------------|------|------|
| vblk-server | 服务端 | 监听 `/tmp/vblk.sock`；每连接独立线程；创建设备与共享内存；worker 处理请求；FD 发送给客户端 |
| vblk-cli-persist | 长连接客户端 | 单连接复用；管理命令 + IO；支持异步日志与 token 重连 |

---
## 架构与数据流

```
客户端 CLI  <JSON 管理命令>  服务端
       |  <==================>  socket(AF_UNIX)
       |---(接收 memfd FDs)---->
       |                        初始化 vring + data (memfd + mmap)
       |<-- 可写/可读共享内存 -->|
       |                          worker 轮询 avail -> I/O -> 填写 used
       | 轮询 used -> 回收描述符/聚合数据
```

内存分区：
- vring 区：自定义 header + desc[] + avail + used（对齐填充）
- data 区：`depth * 4096`，每个描述符 4KB slot，客户端按 `idx*4096` 访问

I/O 链：head(desc0 请求头) -> data(desc1..n) -> resp(desc_last, WRITE 标记)

---
## 管理协议 (JSON 行)

示例：
```
{"cmd":"create","name":"dev1","size":268435456,"queue_depth":16}
{"cmd":"start","name":"dev1"}
{"cmd":"delete","name":"dev1"}
{"cmd":"reconnect","name":"dev1","token":"<hex>"}
{"cmd":"status"}
```
说明：服务端按行解析（换行分隔）；若客户端未发送换行但消息以 `}` 结束，也会被视为一条完整 JSON。

响应：
```
{"ok":true,"msg":"..."}
{"ok":false,"err":"reason"}
```

共享内存请求头（精简）：
```
struct vblk_req_header { uint32_t type; uint32_t _rsvd; uint64_t offset; uint32_t length; uint32_t req_id; };
struct vblk_resp_header { uint32_t status; uint32_t req_id; uint32_t length; uint32_t _rsvd; };
```

---
## 关键约束
- 队列深度：2^n 且 2 ≤ depth ≤ 512
- 设备大小 ≥ 256MB 且 512B 对齐
- offset / length / 文件大小：均需 512B 对齐
- 单请求数据 ≤ 64KB (超出拆分)
- 单描述符数据块 ≤ 4KB (固定 slot 模型)
- 客户端初始并发 ≈ depth/4，自适应范围 [1, depth/2]

---
## 构建 🏗️
依赖：Linux + gcc + pthread + cmake。

安装 (Ubuntu/Debian)：
```bash
sudo apt update && sudo apt install -y build-essential cmake
```

构建：
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```

清理：
```bash
make clean
./scripts/clean_artifacts.sh
```

---
## 快速开始
```bash
cmake -S . -B build && cmake --build build -j
./build/vblk-server &
./build/vblk-cli-persist   # 进入交互 REPL（长连接）
```
REPL 示例：
```
vblk-persist> create dev1 268435456 16
vblk-persist> start dev1
vblk-persist> use dev1
vblk-persist> write data.bin 0
vblk-persist> read out.bin 0 65536
vblk-persist> status
vblk-persist> quit
```

---
## 客户端模式
仅保留长连接模式 (`vblk-cli-persist`)：
- 单连接复用，低延迟/高吞吐
- 异步提交日志可控：设置 `VBLK_ASYNC_LOG=0` 关闭详细异步日志
- 管理命令接收设置了超时（默认 3s），避免服务端异常时卡住

---
## 重连与 Token
- 创建设备生成 32 hex token，写入 `.vblk_token_<name>`
- `reconnect <name>`：优先使用进程内 token，其次加载 token 文件
- 服务端重新发送共享内存 FDs；客户端：
  - 重新 mmap，`last_used = used->idx` 跳过历史完成项
  - 清零 `desc_in_use`，防止重复引用旧内存

---
## 服务端并发与 worker 简述
并发模型：
- 主线程 accept；每个客户端连接创建独立线程处理（`handle_client`）
- 设备全局状态由 `g_dev_mutex` 保护（create/start/delete/status/reconnect）
- 发送 FD 在解锁后进行，避免持锁阻塞

worker：
- 轮询 `avail->idx` (usleep(1000) 降低 CPU)
- `handle_one`：遍历数据描述符 -> 执行 pread/pwrite -> 写响应头 -> 推入 used -> 统计延迟
- 每 64 请求评估平均延迟并调整自适应限制（服务端内部统计）

---
## 测试 🧪
脚本（`tests/`）：

| 脚本 | 功能 |
|------|------|
| tests/boundary_cases.sh | 参数/对齐/尺寸/拆分等边界与异常用例 |
| tests/test_persistent_comprehensive.sh | 长连接客户端全功能流转 |
| tests/test_multi_clients.sh | 多客户端并发创建/读写/状态/重连 |
| tests/test_reconnect_recovery.sh | 单设备断线重连后数据一致性 |
| tests/test_multi_reconnect.sh | 多设备并发断线重连 + 校验 |
| scripts/clean_artifacts.sh | 清理生成/临时文件 |

运行：
```bash
cmake -S . -B build && cmake --build build -j
./tests/boundary_cases.sh
./tests/test_multi_clients.sh
./tests/test_persistent_comprehensive.sh
./tests/test_reconnect_recovery.sh
./tests/test_multi_reconnect.sh
```

---
## 代码阅读地图

| 文件 | 描述 |
|------|------|
| src/server/device.c | 设备结构体 / 创建启动删除 / vring 初始化 / worker & I/O |
| src/server/server_main.c | unix socket 监听 + 多线程连接处理 + JSON 解析 + FD 发送 |
| src/client/cli_persistent.c | 长连接客户端（管理命令 + IO + 异步日志 + 重连） |
| src/common/protocol.h | 常量 / 结构定义 |
| src/common/util.c/.h | 时间与辅助函数 |
| src/common/vring_helper.h | vring 结构体与标志 |

---
## 已完成功能 (摘要)
设备生命周期 / 单队列多设备 / 多客户端并发 / 同步+异步读写(≤64K 自动拆分) / 描述符链(head+data+resp) / 请求跟踪与回收 / Token 鉴权与重连(used 同步 + 描述符重置) / 自适应节流 / 中文 CLI / CMake 构建与测试脚本。

---
## 未来方向
- 二进制协议 (TLV / 定长头) 取代 JSON
- 多队列 + 多 worker + NUMA 亲和
- eventfd / epoll / io_uring 通知替换轮询
- 精细统计 (P95/P99 延迟、带宽、IOPS)
- 更安全的 token / ACL / 权限验证
- 引入单元测试框架 + 覆盖率 + CI
- 零拷贝或减少拷贝 (splice / sendfile / hugepage)
- 性能基准 (顺序 / 随机 / 混合模式)

---
## 测试规划（概要）
1. 队列/容量/对齐参数校验
2. 读写 4K / 64K / >64K 拆分
3. 异步并发节流与 busy 行为
4. 设备删除 (空闲 / 忙状态)
5. 重连恢复 (used 同步 / 描述符重置)

---
## 故障排查 🔧
- 服务器无响应/卡住：
  - 自定义客户端请确保命令以换行结束；或至少以 '}' 结束（服务端已兼容）。
  - 清理残留：`pkill -9 -f vblk-server && rm -f /tmp/vblk.sock`。
- 重连失败：检查 `.vblk_token_<name>` 是否存在且与服务端一致。
- 偏移/长度/文件大小未对齐：所有值需 512B 对齐（脚本与 CLI 会给出中文提示）。
- 关闭异步日志：`VBLK_ASYNC_LOG=0 ./build/vblk-cli-persist`。

