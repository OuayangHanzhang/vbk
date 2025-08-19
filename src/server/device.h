#pragma once
#include <stdint.h>
#include <sys/types.h>
#include <stdbool.h>
#include "../common/protocol.h"
#include <pthread.h>

#define VBLK_MAX_DEV 8

enum vblk_dev_state { VBLK_DEV_INIT=0, VBLK_DEV_READY=1 };

struct vblk_vring_mem {
    int fd_vq;      // ring structures fd
    int fd_data;    // data buffer fd
    void *vq_base;  // mapped ring base
    void *data_base;// mapped data base
    size_t vq_size;
    size_t data_size; // 4k * depth
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
};

struct vblk_device {
    char name[64];
    char token[64]; // 简易访问令牌 (hex)
    int backing_fd;    // disk file
    size_t backing_size;
    unsigned depth;
    enum vblk_dev_state state;
    struct vblk_vring_mem mem;
    uint16_t last_avail_idx; // server processed upto
    uint32_t in_flight; // number outstanding
    pthread_t worker;   // processing thread
    int stop_worker;
    // 自适应节流统计
    uint64_t total_requests;
    uint64_t total_latency_us;
    uint64_t recent_requests[16];  // 环形缓冲区记录最近16个请求时间
    int recent_idx;
    uint32_t adaptive_limit;  // 动态并发限制
};

struct vblk_device* vblk_find(const char *name);
struct vblk_device* vblk_create(const char *name, size_t size, unsigned depth, char *err, size_t errlen);
int vblk_start(struct vblk_device *d, char *err, size_t errlen);
int vblk_delete(const char *name, char *err, size_t errlen);
int vblk_process_kick(struct vblk_device *d);

int vblk_send_fds(int sock, int *fds, int nfds, const char *json);
void vblk_debug_dump();
void vblk_process_all();
void vblk_worker_start(struct vblk_device *d);
void vblk_worker_stop(struct vblk_device *d);
int vblk_build_status(char *buf, size_t sz);
