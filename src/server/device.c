/*
 * device.c
 * ---------------------------------
 * 服务器端设备生命周期与 IO 处理：
 *  - vblk_create / vblk_delete / vblk_start
 *  - 初始化 vring 共享内存布局 (desc/avail/used + data)
 *  - worker 线程循环读取 avail ring -> handle_one -> 写入 used ring
 *  - 基本自适应节流统计 (当前 adaptive_limit 未直接限制处理，仅打印调整)
 */
#define _GNU_SOURCE
#include "device.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include "../common/util.h"
#include <pthread.h>
#include "../common/vring_helper.h"
#include <pthread.h>
#include <sys/time.h>

/* 精确到微秒的时间戳 */
static uint64_t get_time_us() {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return tv.tv_sec * 1000000ULL + tv.tv_usec;
}

static struct vblk_device g_devices[VBLK_MAX_DEV];

static size_t align_up(size_t v, size_t a) { return (v + a - 1) & ~(a - 1); }

struct vblk_device *vblk_find(const char *name) {
    for (int i = 0; i < VBLK_MAX_DEV; i++) {
        if (g_devices[i].name[0] && strcmp(g_devices[i].name, name) == 0)
            return &g_devices[i];
    }
    return NULL;
}

/*
 * init_vring_memory:
 *   1. 计算 vring 布局所需大小 (header + desc + avail + used)
 *   2. 使用 memfd_create 创建匿名共享 FD 并 ftruncate
 *   3. mmap 后写入 header 含 offsets
 */
static int init_vring_memory(struct vblk_device *d, char *err, size_t errlen) {
    size_t depth = d->depth;
    size_t desc_sz = sizeof(struct vring_desc) * depth;
    size_t avail_sz = sizeof(struct vring_avail) + sizeof(uint16_t) * depth;
    size_t used_sz = sizeof(struct vring_used) + sizeof(struct vring_used_elem) * depth;
    size_t header_sz = align_up(sizeof(struct vblk_vring_header), 64);
    size_t vq_total = header_sz + align_up(desc_sz, 64) + align_up(avail_sz, 64) +
                      align_up(used_sz, 64);

    int fd_vq = memfd_create("vq", 0);
    if (fd_vq < 0) {
        snprintf(err, errlen, "创建队列内存失败: %s", strerror(errno));
        return -1;
    }
    if (ftruncate(fd_vq, vq_total) < 0) {
        snprintf(err, errlen, "设置队列内存大小失败: %s", strerror(errno));
        return -1;
    }

    int fd_data = memfd_create("vdata", 0);
    size_t data_sz = 4096 * depth; // 简化: 每 desc 一个 4k slot
    if (fd_data < 0) {
        snprintf(err, errlen, "创建数据内存失败: %s", strerror(errno));
        return -1;
    }
    if (ftruncate(fd_data, data_sz) < 0) {
        snprintf(err, errlen, "设置数据内存大小失败: %s", strerror(errno));
        return -1;
    }

    void *vq_base = mmap(NULL, vq_total, PROT_READ | PROT_WRITE, MAP_SHARED, fd_vq, 0);
    if (vq_base == MAP_FAILED) {
        snprintf(err, errlen, "映射队列内存失败: %s", strerror(errno));
        return -1;
    }
    void *data_base = mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd_data, 0);
    if (data_base == MAP_FAILED) {
        snprintf(err, errlen, "映射数据内存失败: %s", strerror(errno));
        return -1;
    }

    memset(vq_base, 0, vq_total);
    memset(data_base, 0, data_sz);

    d->mem.fd_vq = fd_vq;
    d->mem.fd_data = fd_data;
    d->mem.vq_base = vq_base;
    d->mem.data_base = data_base;
    d->mem.vq_size = vq_total;
    d->mem.data_size = data_sz;

    // layout
    char *p = (char *)vq_base;
    struct vblk_vring_header *hdr = (struct vblk_vring_header *)p;
    p += header_sz;
    d->mem.desc = (struct vring_desc *)p;
    p += align_up(desc_sz, 64);
    d->mem.avail = (struct vring_avail *)p;
    p += align_up(avail_sz, 64);
    d->mem.used = (struct vring_used *)p;
    d->mem.desc[0].addr = 0; // zero just to ensure access
    hdr->magic = VBLK_VRING_MAGIC;
    hdr->version = 1;
    hdr->depth = depth;
    hdr->desc_off = (uint32_t)((char *)d->mem.desc - (char *)vq_base);
    hdr->avail_off = (uint32_t)((char *)d->mem.avail - (char *)vq_base);
    hdr->used_off = (uint32_t)((char *)d->mem.used - (char *)vq_base);

    return 0;
}

struct vblk_device *vblk_create(const char *name, size_t size, unsigned depth, char *err,
                                size_t errlen) {
    if (vblk_find(name)) {
        snprintf(err, errlen, "设备已存在");
        return NULL;
    }
    if (depth < VBLK_MIN_QUEUE || depth > VBLK_MAX_QUEUE || (depth & (depth - 1))) {
        snprintf(err, errlen, "队列深度无效");
        return NULL;
    }
    if (size < 256ULL * 1024 * 1024 || size % VBLK_SECTOR) {
        snprintf(err, errlen, "设备大小无效");
        return NULL;
    }
    int slot = -1;
    for (int i = 0; i < VBLK_MAX_DEV; i++)
        if (!g_devices[i].name[0]) {
            slot = i;
            break;
        }
    if (slot < 0) {
        snprintf(err, errlen, "设备槽位已满");
        return NULL;
    }
    struct vblk_device *d = &g_devices[slot];
    memset(d, 0, sizeof(*d));
    snprintf(d->name, sizeof(d->name), "%s", name);
    // 生成 16 字节随机 token -> hex
    unsigned char rbytes[16];
    int urfd = open("/dev/urandom", O_RDONLY);
    if (urfd >= 0) {
        ssize_t rn = read(urfd, rbytes, sizeof(rbytes));
        (void)rn;
        close(urfd);
    } else
        memset(rbytes, 0, sizeof(rbytes));
    static const char *hex = "0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        d->token[i * 2] = hex[(rbytes[i] >> 4) & 0xF];
        d->token[i * 2 + 1] = hex[rbytes[i] & 0xF];
    }
    d->token[32] = '\0';
    d->backing_size = size;
    d->depth = depth;
    d->state = VBLK_DEV_INIT;
    d->last_avail_idx = 0;
    d->in_flight = 0;
    // 初始化自适应节流
    d->total_requests = 0;
    d->total_latency_us = 0;
    d->recent_idx = 0;
    d->adaptive_limit = depth / 4; // 初始限制为队列深度的1/4
    memset(d->recent_requests, 0, sizeof(d->recent_requests));

    char path[256];
    snprintf(path, sizeof(path), "vblk-%s.disk", name);
    int fd = open(path, O_RDWR | O_CREAT, 0644);
    if (fd < 0) {
        snprintf(err, errlen, "打开文件失败: %s", strerror(errno));
        memset(d, 0, sizeof(*d));
        return NULL;
    }
    if (ftruncate(fd, size) < 0) {
        snprintf(err, errlen, "设置文件大小失败: %s", strerror(errno));
        close(fd);
        memset(d, 0, sizeof(*d));
        return NULL;
    }
    d->backing_fd = fd;

    if (init_vring_memory(d, err, errlen) < 0) {
        close(fd);
        memset(d, 0, sizeof(*d));
        return NULL;
    }
    return d;
}

int vblk_start(struct vblk_device *d, char *err, size_t errlen) {
    if (!d) {
        snprintf(err, errlen, "设备为空");
        return -1;
    }
    d->state = VBLK_DEV_READY;
    vblk_worker_start(d);
    return 0;
}

int vblk_delete(const char *name, char *err, size_t errlen) {
    struct vblk_device *d = vblk_find(name);
    if (!d) {
        snprintf(err, errlen, "设备未找到");
        return -1;
    }
    if (d->in_flight) {
        snprintf(err, errlen, "设备忙碌中");
        return VBLK_BUSY;
    }
    vblk_worker_stop(d);
    munmap(d->mem.vq_base, d->mem.vq_size);
    munmap(d->mem.data_base, d->mem.data_size);
    close(d->mem.fd_vq);
    close(d->mem.fd_data);
    close(d->backing_fd);
    char path[256];
    snprintf(path, sizeof(path), "vblk-%s.disk", d->name);
    unlink(path);
    memset(d, 0, sizeof(*d));
    return 0;
}

int vblk_process_kick(struct vblk_device *d) {
    /* 预留: 外部显式触发处理 (当前 worker 已自动轮询) */
    return 0;
}

/*
 * handle_one:
 *   解析 head 描述符 -> 遍历数据描述符 (直到 WRITE 标记的响应描述符)
 *   根据 req->type 执行 pwrite/pread，构造响应头并写入 used ring。
 *   收集请求延迟用于自适应统计。
 */
static void handle_one(struct vblk_device *d, uint16_t head) {
    uint64_t start_time = get_time_us();
    d->in_flight++; // track busy
    if (head >= d->depth) {
        if (d->in_flight)
            d->in_flight--;
        return;
    }
    struct vring_desc *desc_arr = d->mem.desc;
    struct vring_desc *head_d = &desc_arr[head];
    struct vblk_req_header *req =
        (struct vblk_req_header *)((char *)d->mem.data_base + head_d->addr);
    uint32_t target = req->length;
    uint32_t processed = 0;
    uint64_t off = req->offset;
    int status = 0;
    // traverse data descriptors until we meet a WRITE (resp) descriptor
    uint16_t cur = head_d->next;
    uint16_t resp_idx = d->depth;
    while (cur < d->depth) {
        struct vring_desc *dsc = &desc_arr[cur];
        if (dsc->flags & VRING_DESC_F_WRITE) {
            resp_idx = cur;
            break;
        }
        size_t chunk = dsc->len;
        if (processed + chunk > target)
            chunk = target - processed;
        void *buf = (char *)d->mem.data_base + dsc->addr;
        if (req->type == VBLK_REQ_WRITE) {
            if (pwrite(d->backing_fd, buf, chunk, off) != (ssize_t)chunk) {
                status = -1;
                break;
            }
        } else { // READ
            if (pread(d->backing_fd, buf, chunk, off) != (ssize_t)chunk) {
                status = -1;
                break;
            }
        }
        off += chunk;
        processed += chunk;
        if (!(dsc->flags & VRING_DESC_F_NEXT))
            break; // no further (unexpected if no resp yet)
        cur = dsc->next;
    }
    if (resp_idx == d->depth) { // if not found, try current as resp when flags indicate WRITE
        if (cur < d->depth && (desc_arr[cur].flags & VRING_DESC_F_WRITE))
            resp_idx = cur;
    }
    if (req->type == VBLK_REQ_READ && status == 0) {
        // data already placed into shared buffers by pread above
    }
    if (resp_idx < d->depth) {
        struct vring_desc *resp_d = &desc_arr[resp_idx];
        struct vblk_resp_header *resp =
            (struct vblk_resp_header *)((char *)d->mem.data_base + resp_d->addr);
        resp->status = (status == 0) ? 0 : 1;
        resp->req_id = req->req_id;
        resp->length = processed;
    }
    // push used entry
    uint16_t uidx = d->mem.used->idx % d->depth;
    d->mem.used->ring[uidx].id = head;
    d->mem.used->ring[uidx].len = processed;
    __sync_synchronize();
    d->mem.used->idx++;
    if (d->in_flight > 0)
        d->in_flight--;

    // 记录延迟并更新自适应限制
    uint64_t latency = get_time_us() - start_time;
    d->total_requests++;
    d->total_latency_us += latency;
    d->recent_requests[d->recent_idx] = latency;
    d->recent_idx = (d->recent_idx + 1) % 16;

    // 每处理64个请求重新评估限制
    if ((d->total_requests % 64) == 0) {
        uint64_t avg_recent = 0;
        int count = 0;
        for (int i = 0; i < 16; i++) {
            if (d->recent_requests[i] > 0) {
                avg_recent += d->recent_requests[i];
                count++;
            }
        }
        if (count > 0) {
            avg_recent /= count;
            uint32_t old_limit = d->adaptive_limit;
            // 如果平均延迟较低且队列利用率高，增加限制
            if (avg_recent < 1000 && d->in_flight >= d->adaptive_limit * 3 / 4) {
                d->adaptive_limit = (d->adaptive_limit * 5) / 4; // 增加25%
                if (d->adaptive_limit > d->depth * 3 / 4)
                    d->adaptive_limit = d->depth * 3 / 4;
            }
            // 如果平均延迟较高，减少限制
            else if (avg_recent > 5000) {
                d->adaptive_limit = (d->adaptive_limit * 3) / 4; // 减少25%
                if (d->adaptive_limit < 2)
                    d->adaptive_limit = 2;
            }
            if (d->adaptive_limit != old_limit) {
                printf("[ADAPTIVE] device %s: limit %u->%u (avg_latency=%lluus)\n", d->name,
                       old_limit, d->adaptive_limit, (unsigned long long)avg_recent);
            }
        }
    }
}

/*
 * worker_thread:
 *   持续检查 avail ring 的新 head，逐个调用 handle_one；简单 usleep 轮询实现。
 */
static void *worker_thread(void *arg) {
    struct vblk_device *d = (struct vblk_device *)arg;
    while (!d->stop_worker) {
        if (d->state != VBLK_DEV_READY) {
            usleep(1000);
            continue;
        }
        while (d->last_avail_idx != d->mem.avail->idx) {
            uint16_t slot = d->last_avail_idx % d->depth;
            uint16_t head = d->mem.avail->ring[slot];
            handle_one(d, head);
            d->last_avail_idx++;
        }
        usleep(1000);
    }
    return NULL;
}

void vblk_worker_start(struct vblk_device *d) {
    d->stop_worker = 0;
    pthread_create(&d->worker, NULL, worker_thread, d);
}
void vblk_worker_stop(struct vblk_device *d) {
    d->stop_worker = 1;
    if (d->worker)
        pthread_join(d->worker, NULL);
}

int vblk_send_fds(int sock, int *fds, int nfds, const char *json) {
    struct msghdr msg = {0};
    struct iovec iov;
    iov.iov_base = (void *)json;
    iov.iov_len = strlen(json);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;

    char cmsgbuf[CMSG_SPACE(sizeof(int) * 8)];
    memset(cmsgbuf, 0, sizeof(cmsgbuf));
    if (nfds > 0) {
        msg.msg_control = cmsgbuf;
        msg.msg_controllen = CMSG_SPACE(sizeof(int) * nfds);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * nfds);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * nfds);
    }
    if (sendmsg(sock, &msg, 0) < 0)
        return -1;
    return 0;
}

void vblk_debug_dump() {
    fprintf(stderr, "[DUMP]\n");
    for (int i = 0; i < VBLK_MAX_DEV; i++)
        if (g_devices[i].name[0])
            fprintf(stderr, " slot %d name=%s state=%d depth=%u\n", i, g_devices[i].name,
                    g_devices[i].state, g_devices[i].depth);
}

/* 备用实现 (未使用): 单次处理逻辑的另一版本 */
static void handle_req(struct vblk_device *d, uint16_t head) {
    if (head >= d->depth)
        return;
    struct vring_desc *desc = d->mem.desc;
    struct vring_desc *h = &desc[head];
    struct vblk_req_header *rh =
        (struct vblk_req_header *)((char *)d->mem.data_base + h->addr);
    uint32_t want = rh->length;
    if (rh->offset + want > d->backing_size) {
        if (rh->offset >= d->backing_size)
            want = 0;
        else
            want = d->backing_size - rh->offset;
    }
    uint32_t done = 0;
    uint64_t off = rh->offset;
    uint16_t cur = h->next; // first data desc
    // traverse data desc until resp (WRITE flag) encountered
    while (cur < d->depth) {
        struct vring_desc *dsc = &desc[cur];
        if (dsc->flags & VRING_DESC_F_WRITE)
            break; // resp descriptor
        size_t chunk = dsc->len;
        if (done + chunk > want)
            chunk = want - done;
        void *buf = (char *)d->mem.data_base + dsc->addr;
        if (rh->type == VBLK_REQ_WRITE) {
            if (pwrite(d->backing_fd, buf, chunk, off) != (ssize_t)chunk)
                break;
        } else {
            if (pread(d->backing_fd, buf, chunk, off) != (ssize_t)chunk)
                break;
        }
        off += chunk;
        done += chunk;
        if (!(dsc->flags & VRING_DESC_F_NEXT)) {
            cur = dsc->next;
            break;
        }
        cur = dsc->next;
        if (done >= want)
            break;
    }
    // cur should now be resp descriptor index (cur < depth and WRITE flag) or invalid
    if (cur < d->depth) {
        struct vring_desc *resp_d = &desc[cur];
        if (resp_d->flags & VRING_DESC_F_WRITE) {
            struct vblk_resp_header *resp =
                (struct vblk_resp_header *)((char *)d->mem.data_base + resp_d->addr);
            resp->status = 0;
            resp->req_id = rh->req_id;
            resp->length = done;
        }
    }
    // push used entry
    struct vring_used *used = d->mem.used;
    uint16_t uidx = used->idx % d->depth;
    used->ring[uidx].id = head;
    used->ring[uidx].len = done;
    __sync_synchronize();
    used->idx++;
}

void vblk_process_all() {
    for (int i = 0; i < VBLK_MAX_DEV; i++) {
        struct vblk_device *d = &g_devices[i];
        if (!d->name[0] || d->state != VBLK_DEV_READY)
            continue;
        struct vring_avail *av = d->mem.avail;
        while (d->last_avail_idx != av->idx) {
            uint16_t aidx = d->last_avail_idx % d->depth;
            uint16_t head = av->ring[aidx];
            handle_req(d, head);
            d->last_avail_idx++;
        }
    }
}

int vblk_build_status(char *buf, size_t sz) {
    size_t off = 0;
    int n = snprintf(buf + off, sz - off, "{\"ok\":true,\"devices\":[");
    if (n < 0)
        return -1;
    off += n;
    int first = 1;
    for (int i = 0; i < VBLK_MAX_DEV; i++) {
        struct vblk_device *d = &g_devices[i];
        if (!d->name[0])
            continue;
        n = snprintf(buf + off, sz - off,
                     "%s{\"name\":\"%s\",\"state\":%d,\"depth\":%u,\"in_flight\":%u,\"token\":\"%s\"}",
                     first ? "" : ",", d->name, d->state, d->depth, d->in_flight, d->token);
        if (n < 0 || (size_t)n >= sz - off)
            break;
        off += n;
        first = 0;
    }
    if (off < sz - 3) {
        buf[off++] = ']';
        buf[off++] = '}';
        buf[off++] = '\0';
    }
    return 0;
}
