#pragma once
#include <stdint.h>
#include <stddef.h>

// vring 基础结构 (简化版) -------------------------------------------------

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
    uint16_t idx; // next avail slot
    uint16_t ring[]; // descriptor indices
};

struct vring_used_elem {
    uint32_t id;  // head descriptor index
    uint32_t len; // bytes written (for READ)
};
struct vring_used {
    uint16_t flags;
    uint16_t idx; // next used slot
    struct vring_used_elem ring[]; // used elements
};

struct vring_layout {
    unsigned int num; // queue depth
    // Flexible offsets inside shared memory region for desc/avail/used
    // 实际运行时计算
};

// 共享内存首部: 描述各段偏移
struct vblk_vring_header {
    uint32_t magic;      // 'VBLK'
    uint16_t version;    // 1
    uint16_t depth;      // queue depth
    uint32_t desc_off;   // offset to desc array
    uint32_t avail_off;  // offset to avail struct
    uint32_t used_off;   // offset to used struct
};

#define VBLK_VRING_MAGIC 0x56424c4bU

// 请求/响应头 --------------------------------------------------------------

enum vblk_req_type { VBLK_REQ_READ = 0, VBLK_REQ_WRITE = 1 };

struct vblk_req_header {
    uint32_t type;   // vblk_req_type
    uint32_t _rsvd;
    uint64_t offset; // 512B 对齐
    uint32_t length; // <= 64K
    uint32_t req_id; // 客户端生成
};

struct vblk_resp_header {
    uint32_t status; // 0 OK
    uint32_t req_id;
    uint32_t length; // 实际 IO 字节数
    uint32_t _rsvd;
};

// 共享内存布局 (简化说明):
// [ vring_desc[num] | padding ]
// [ vring_avail + ring[num] + pad ]
// [ vring_used  + ring[num] ]
// [ data buffer ... ]

// 管理命令 JSON 关键词 (便于常量化)
#define CMD_CREATE  "create"
#define CMD_START   "start"
#define CMD_DELETE  "delete"
#define CMD_READ    "read"
#define CMD_WRITE   "write"
#define CMD_STATUS  "status"
#define CMD_RECONN  "reconnect"

// 状态码
#define VBLK_OK 0
#define VBLK_ERR -1
#define VBLK_BUSY 1

// 限制
#define VBLK_MIN_QUEUE 2
#define VBLK_MAX_QUEUE 512
#define VBLK_MAX_REQ_DATA (64*1024)
#define VBLK_MAX_DESC_DATA (4*1024)
#define VBLK_SECTOR 512

static inline int vblk_align512(uint64_t v){ return (v % VBLK_SECTOR)==0; }
