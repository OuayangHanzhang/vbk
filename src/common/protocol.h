/*
 * protocol.h
 * ---------------------------------
 * 定义 vblk 客户端与服务器共享内存 (vring) 结构、请求/响应协议、常量限制与命令关键字。
 * 该头文件既被 server 端 (device.c / server_main.c) 引用，也被 client 侧 CLI 程序引用。
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

/* ================= vring 基础结构 (简化版) ================= */

struct vring_desc {
    uint64_t addr;   // 共享内存内相对偏移 (不用物理地址)
    uint32_t len;
    uint16_t flags;
    uint16_t next;
};

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2

struct vring_avail {
    uint16_t flags;
    uint16_t idx;      // 下一个可用槽位 (生产者写入，消费者读取)
    uint16_t ring[];   // head 描述符索引数组 (深度 = queue depth)
};

struct vring_used_elem {
    uint32_t id;  // 对应提交的 head 描述符索引
    uint32_t len; // 已处理字节数 (READ 时有效)
};
struct vring_used {
    uint16_t flags;
    uint16_t idx;               // 下一个写入位置 (生产者=server)
    struct vring_used_elem ring[];
};

struct vring_layout {
    unsigned int num; // queue depth (保留：实际构建阶段用 header 偏移取代)
};

/* 共享内存首部: 描述各段相对偏移，客户端 mmap 后用以计算指针 */
struct vblk_vring_header {
    uint32_t magic;      // 'VBLK'
    uint16_t version;    // 1
    uint16_t depth;      // queue depth
    uint32_t desc_off;   // offset to desc array
    uint32_t avail_off;  // offset to avail struct
    uint32_t used_off;   // offset to used struct
};

#define VBLK_VRING_MAGIC 0x56424c4bU

/* ================= 请求 / 响应头 ================= */

enum vblk_req_type { VBLK_REQ_READ = 0, VBLK_REQ_WRITE = 1 };

struct vblk_req_header {
    uint32_t type;   // vblk_req_type
    uint32_t _rsvd;
    uint64_t offset; // 512B 对齐
    uint32_t length; // 请求数据字节数 (<= 64K)
    uint32_t req_id; // 客户端生成，用于匹配响应
};

struct vblk_resp_header {
    uint32_t status; // 0 OK
    uint32_t req_id;
    uint32_t length; // 实际 IO 字节数
    uint32_t _rsvd;
};

/*
 * 共享内存布局 (逻辑顺序):
 *   header | desc[num] | avail + ring[num] | used + ring[num] | data buffer ...
 * 实际内存中各段按 64B 对齐。data buffer 部分供请求数据和响应头存放。
 */

/* 管理命令 JSON 关键词 */
#define CMD_CREATE  "create"
#define CMD_START   "start"
#define CMD_DELETE  "delete"
#define CMD_READ    "read"
#define CMD_WRITE   "write"
#define CMD_STATUS  "status"
#define CMD_RECONN  "reconnect"

/* 状态码 */
#define VBLK_OK 0
#define VBLK_ERR -1
#define VBLK_BUSY 1

/* 协议限制/常量 */
#define VBLK_MIN_QUEUE 2
#define VBLK_MAX_QUEUE 512
#define VBLK_MAX_REQ_DATA (64*1024)
#define VBLK_MAX_DESC_DATA (4*1024)
#define VBLK_SECTOR 512

static inline int vblk_align512(uint64_t v){ return (v % VBLK_SECTOR)==0; }
