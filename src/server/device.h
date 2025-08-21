/*
 * device.h
 * ---------------------------------
 * 定义服务器端虚拟块设备结构与相关操作接口。
 * 每个 vblk_device 表示一个后备文件 + vring 共享内存对。
 */
#pragma once
#include <stdint.h>
#include <sys/types.h>
#include <stdbool.h>
#include "../common/protocol.h"
#include <pthread.h>

#define VBLK_MAX_DEV 8

enum vblk_dev_state { VBLK_DEV_INIT=0, VBLK_DEV_READY=1 };

struct vblk_vring_mem {
    int fd_vq;          // vring 结构共享内存 FD
    int fd_data;        // 数据区共享内存 FD
    void *vq_base;      // vring 映射起始地址
    void *data_base;    // 数据区映射起始地址
    size_t vq_size;     // vring 区域总大小
    size_t data_size;   // 数据区域大小 (4K * depth)
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
};

struct vblk_device {
    char name[64];
    char token[64];           // 访问令牌 (客户端重连使用)
    int backing_fd;           // 后备磁盘文件 FD
    size_t backing_size;      // 设备容量 (字节)
    unsigned depth;           // 队列深度
    enum vblk_dev_state state; // INIT / READY
    struct vblk_vring_mem mem; // 共享内存句柄 + 指针
    uint16_t last_avail_idx;  // 已处理的最后 avail 索引 (驱动侧进度)
    uint32_t in_flight;       // 当前处理中请求数
    pthread_t worker;         // 处理线程 (异步循环)
    int stop_worker;          // 线程退出标志
    /* 自适应节流统计 */
    uint64_t total_requests;
    uint64_t total_latency_us;
    uint64_t recent_requests[16];  // 最近请求延迟记录 (环形缓冲)
    int recent_idx;
    uint32_t adaptive_limit;       // 基于延迟调整的并发上限 (当前示例逻辑未强制执行)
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
