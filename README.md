# vblk 虚拟块设备系统 (轻量学习/演示版)

一个基于 Unix Domain Socket + 共享内存 (memfd + vring) 的用户态虚拟块设备原型，聚焦于：

* 设备生命周期：create / start / delete
* 共享内存 vring 队列：desc / avail / used 交互
* 同步 & 异步块读写 + 请求拆分聚合
* 多设备会话与 token 重连恢复（used 指针同步 + 描述符重置）
* 客户端自适应节流（基于 busy 事件动态调整并发）
* 简洁 JSON 行协议（易调试，可替换为二进制）
* CMake + Make 双构建 / 测试脚本 / CPack 打包

> 定位：教学与实验，帮助理解 virtio/vring 风格的环队列 I/O 处理。非生产级，未做安全/鲁棒性强化。

---
## 目录结构

```
src/
   common/          公共协议、工具与 vring 辅助
   server/          服务器：设备、worker、FD 发送
   client/          多种客户端 (短连接 / 长连接 / 多设备 REPL)
scripts/           测试与清理脚本
tests/             集成/边界测试脚本
CMakeLists.txt     CMake 构建入口
Makefile           传统构建
CMAKE_GUIDE.md     详细 CMake 使用说明
```

主要二进制：

| 可执行文件 | 角色 | 特点 |
|------------|------|------|
| vblk-server | 服务端 | 监听 `/tmp/vblk.sock`，创建设备与共享内存，worker 处理请求 |
| vblk-cli-short | 短连接客户端 | 每命令新建连接，易脚本化 |
| vblk-cli-persist | 长连接客户端 | 复用连接，降低开销 |
| (cli_multi.c) | 多设备交互 CLI | REPL；支持 create/start/use/write/read/status/reconnect |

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
* vring 区：自定义 header + desc[] + avail + used（对齐填充）
* data 区：`depth * 4096`，每个描述符 4KB slot，客户端按 `idx*4096` 访问

I/O 链：head(desc0 请求头) -> data(desc1..n) -> resp(desc_last, WRITE 标记)

---
## 管理协议 (JSON 行)

示例：
```
{"cmd":"create","name":"dev1","size":268435456,"queue_depth":128}
{"cmd":"start","name":"dev1"}
{"cmd":"delete","name":"dev1"}
{"cmd":"reconnect","name":"dev1","token":"<opt>"}
{"cmd":"status"}
{"cmd":"read","name":"dev1","offset":0,"length":4096,"mode":"sync"}
{"cmd":"write","name":"dev1","offset":0,"infile":"in.bin","mode":"sync"}
```
响应：
```
{"ok":true,"msg":"","data":{...}}
{"ok":false,"err":"reason"}
```

共享内存请求头（精简）：
```
struct vblk_req_header { uint32_t type; uint32_t reserved; uint64_t offset; uint32_t length; uint32_t req_id; };
struct vblk_resp_header { uint32_t status; uint32_t req_id; uint32_t length; uint32_t reserved; };
```

---
## 关键约束
* 队列深度：2^n 且 2 ≤ depth ≤ 512
* 设备大小 ≥ 256MB 且 512B 对齐
* offset / length / 文件大小：均需 512B 对齐
* 单请求数据 ≤ 64KB (超出拆分)
* 单描述符数据块 ≤ 4KB (固定 slot 模型)
* 客户端初始并发 ≈ depth/4，自适应范围 [1, depth/2]

---
## 构建 🏗️
依赖：Linux + gcc + pthread + (可选) cmake。

安装 (Ubuntu/Debian)：
```bash
sudo apt update && sudo apt install -y build-essential cmake
```

### CMake (推荐)
```bash
mkdir -p build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
make -j$(nproc)
```
常用目标：`vblk-server` / `vblk-cli-short` / `vblk-cli-persist` / `make test-all` / `make package` / `make install`。

### 传统 Makefile
```bash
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
mkdir build && cd build && cmake .. && make -j$(nproc)
./vblk-server &
./vblk-cli-persist   # 进入交互 REPL
```
REPL 示例：
```
vblk> create dev1 268435456 16
vblk> start dev1
vblk> use dev1
vblk> write data.bin 0
vblk> read out.bin 0 65536
vblk> status
vblk> quit
```

---
## 客户端模式对比
| 模式 | 连接策略 | 场景 | 优点 | 缺点 |
|------|----------|------|------|------|
| 短连接 (`vblk-cli-short`) | 每命令新连接 | 零散脚本 | 实现简单 | 额外系统调用开销 |
| 长连接 (`vblk-cli-persist`) | 单连接复用 | 高频/交互 | 低延迟/高吞吐 | 需管理状态 |
| 多设备 REPL (`cli_multi.c`) | 单进程多会话 | 调试/演示 | 支持重连/节流 | 复杂度更高 |

4 命令测试：短连接 0.013s vs 长连接 0.008s (~38% 减少)。

---
## 重连与 Token
* 创建设备生成 32 hex token，写入 `.vblk_token_<name>`
* `reconnect <name>`：优先使用进程内 token，其次加载 token 文件
* 服务端重新发送共享内存 FDs；客户端：
   * 重新 mmap，`last_used = used->idx` 跳过历史完成项
   * 清零 `desc_in_use`，防止重复引用旧内存

---
## 自适应节流 (客户端侧)
* 指标：申请描述符失败次数 (busy)
* 规则：
   * 每秒窗口 busy > 10 → 并发 `client_limit--` (≥1)
   * busy < 3 且 `client_limit < depth/2` → `client_limit++`
   * 提交前若 `pending_requests >= client_limit` → 轮询 + sleep 等待
* 日志示例：`[节流] 设备=dev1 并发限制=4 待处理=4`

---
## 服务端 worker 简述
* 轮询 `avail->idx` (usleep(1000) 降低 CPU)
* `handle_one`：遍历数据描述符 → 执行 pread/pwrite → 写响应头 → 推入 used → 统计延迟
* 每 64 请求评估平均延迟并调整自适应限制（服务端内部统计，独立于客户端）

---
## 测试 🧪
脚本（`scripts/`）：
| 脚本 | 功能 |
|------|------|
| test_multi.sh | 多设备创建/读写/校验 |
| test_reconnect_recovery.sh | 重连 + 状态恢复 |
| test_connection_comparison.sh | 连接模式性能对比 |
| clean_artifacts.sh | 清理生成/临时文件 |
运行：
```bash
make test-all
ctest --verbose
./scripts/test_multi.sh
```

---
## 打包 📦
```bash
cd build
make package   # 生成 TGZ / (可能) DEB
```
使用 CPack，元数据见 `CMakeLists.txt`。

---
## 清理 / 回收
* 删除构建目录：`rm -rf build`
* 清理磁盘文件 / token：`./scripts/clean_artifacts.sh`

---
## 代码阅读地图
| 文件 | 描述 |
|------|------|
| src/server/device.c | 设备结构体 / 创建启动删除 / vring 初始化 / worker & I/O |
| src/server/server_main.c | unix socket 监听 + JSON 命令解析 + FD 发送 |
| src/client/cli_multi.c | 多设备 REPL + I/O 提交 + 自适应节流 + 重连 |
| src/client/cli_persistent.c | 长连接简化客户端 |
| src/client/cli.c | 短连接示例 |
| src/common/protocol.h | 常量 / 结构定义 |
| src/common/util.c/.h | 时间与辅助函数 |
| src/common/vring_helper.h | vring 结构体与标志 |

---
## 已完成功能 (摘要)
设备生命周期 / 单队列多设备 / 同步+异步读写(≤64K 自动拆分) / 描述符链(head+data+resp) / 请求跟踪与回收 / Token 鉴权与重连 (used 同步 + 描述符重置) / 自适应节流 / 中文 CLI / CMake+CTest+CPack。


---
## 未来方向
* 二进制协议 (TLV / 定长头) 取代 JSON
* 多队列 + 多 worker + NUMA 亲和
* eventfd / epoll / io_uring 通知替换轮询
* 精细统计 (P95/P99 延迟、带宽、IOPS)
* 更安全的 token / ACL / 权限验证
* 引入单元测试框架 + 覆盖率 + CI
* 零拷贝或减少拷贝 (splice / sendfile / hugepage)
* 性能基准 (顺序 / 随机 / 混合模式)


---
## 多设备 CLI 命令表
```
create <name> <size_bytes> <queue_depth>
start <name>
reconnect <name>
delete <name>
use <name>
devices
write <file> <offset> [async]
read <outfile> <offset> <length> [async]
status      # 本地未完成请求
sstatus     # 服务端聚合状态
quit
```
注意：offset/length/文件大小需 512B 对齐；单请求最大 64K；更大读写自动拆分。

---
## 测试规划（概要）
1. 队列/容量/对齐参数校验
2. 读写 4K / 64K / >64K 拆分
3. 异步并发节流与 busy 行为
4. 设备删除 (空闲 / 忙状态)
5. 重连恢复 (used 同步 / 描述符重置)

## CLI 命令速查
```
create <name> <size_bytes> <queue_depth>
start <name>
reconnect <name>
delete <name>
use <name>
devices
write <file> <offset> [async]
read <outfile> <offset> <length> [async]
status
sstatus
quit
```
约束：offset/length/文件大小 512B 对齐；单请求 ≤64K，自动拆分读写。
