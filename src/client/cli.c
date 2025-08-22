/*
 * cli.c (短连接单设备 CLI)
 * ---------------------------------
 * 特点:
 *  - 每条命令使用一次性 Unix 域套接字连接
 *  - 仅维护单个当前设备 (g_dev)
 *  - 支持同步与简单异步 (提交失败时以 pending 队列缓存)
 *  - 自动尝试附着已有设备 (auto_attach_first_device)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <errno.h>
#include "../common/protocol.h"
#include "../common/util.h"

#define SOCK_PATH "/tmp/vblk.sock"

struct session_dev {
    char name[64];            // 设备名
    int fd_vq;                // vring FD
    int fd_data;              // data FD
    void *vq_base;            // vring 映射基址
    void *data_base;          // data 映射基址
    size_t vq_size;           // vring 区大小
    size_t data_size;         // data 区大小
    unsigned depth;           // 队列深度
    int ready;                // 已启动标志
    struct vblk_vring_header *hdr;
    struct vring_desc *desc;
    struct vring_avail *avail;
    struct vring_used *used;
    uint16_t last_used;       // 已消费的 used->idx
    uint8_t *desc_in_use;     // 本地描述符占用位图
};

static struct session_dev g_dev; // 单设备示例，可扩展
static uint32_t g_req_id = 1;
static int auto_attached_once = 0;
static uint16_t alloc_cursor = 0; // 轮转分配起点
/* 异步分片剩余请求 (队列忙时挂起) */
struct pending_req {
    int used;
    int is_write;
    char file[128];
    uint64_t offset;
    size_t remaining;
};
static struct pending_req pendings[32];
static void try_resume_pending();

// 前置声明
static int recv_fds_json(int sock, int *fds, int maxfds, char *json, size_t jsonsz);
static void map_header_and_sections();
static int auto_attach_first_device();

static int connect_server() {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(fd);
        return -1;
    }
    return fd;
}

// ... existing code ... (moved auto_attach_first_device to bottom)

static int recv_fds_json(int sock, int *fds, int maxfds, char *json, size_t jsonsz) {
    struct msghdr msg = {0};
    struct iovec iov;
    iov.iov_base = json;
    iov.iov_len = jsonsz - 1;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    char cbuf[CMSG_SPACE(sizeof(int) * 8)];
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    ssize_t n = recvmsg(sock, &msg, 0);
    if (n <= 0)
        return -1;
    json[n] = 0;
    int nfds = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            nfds = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            if (nfds > maxfds)
                nfds = maxfds;
            memcpy(fds, CMSG_DATA(c), sizeof(int) * nfds);
        }
    }
    return nfds;
}

/* 基于 header 偏移建立 desc/avail/used 指针并初始化本地状态 */
static void map_header_and_sections() {
    if (!g_dev.vq_base)
        return;
    g_dev.hdr = (struct vblk_vring_header *)g_dev.vq_base;
    if (g_dev.hdr->magic != VBLK_VRING_MAGIC) {
        fprintf(stderr, "bad magic\n");
        return;
    }
    g_dev.depth = g_dev.hdr->depth;
    g_dev.desc = (struct vring_desc *)((char *)g_dev.vq_base + g_dev.hdr->desc_off);
    g_dev.avail = (struct vring_avail *)((char *)g_dev.vq_base + g_dev.hdr->avail_off);
    g_dev.used = (struct vring_used *)((char *)g_dev.vq_base + g_dev.hdr->used_off);
    g_dev.last_used = 0;
    if (g_dev.desc_in_use)
        free(g_dev.desc_in_use);
    g_dev.desc_in_use = calloc(g_dev.depth, 1);
}

static void cmd_create(char *name, size_t size, unsigned depth) {
    int sock = connect_server();
    if (sock < 0)
        return;
    char line[256];
    snprintf(line, sizeof(line),
             "{\"cmd\":\"create\",\"name\":\"%s\",\"size\":%zu,\"queue_depth\":%u}\n",
             name, size, depth);
    if (write(sock, line, strlen(line)) < 0) {
        perror("write");
        close(sock);
        return;
    }
    int fds[4];
    char json[512];
    int nfds = recv_fds_json(sock, fds, 4, json, sizeof(json));
    printf("server: %s", json);
    if (strstr(json, "\"ok\":true")) {
        if (nfds >= 2) {
            memset(&g_dev, 0, sizeof(g_dev));
            snprintf(g_dev.name, sizeof(g_dev.name), "%s", name);
            g_dev.fd_vq = fds[0];
            g_dev.fd_data = fds[1];
            // parse sizes
            size_t vq_sz = 0, data_sz = 0;
            unsigned depth_resp = depth;
            if (strstr(json, "vq_size"))
                sscanf(strstr(json, "vq_size"), "vq_size\"%*[^0-9]%zu", &vq_sz);
            if (strstr(json, "data_size"))
                sscanf(strstr(json, "data_size"), "data_size\"%*[^0-9]%zu", &data_sz);
            if (strstr(json, "depth"))
                sscanf(strstr(json, "depth"), "depth\"%*[^0-9]%u", &depth_resp);
            g_dev.vq_size = vq_sz;
            g_dev.data_size = data_sz;
            g_dev.depth = depth_resp;
            g_dev.vq_base = mmap(NULL, vq_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_vq, 0);
            g_dev.data_base =
                mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_data, 0);
            map_header_and_sections();
            printf("mapped vq=%p data=%p depth=%u\n", g_dev.vq_base, g_dev.data_base, g_dev.depth);
        }
    }
    close(sock);
}

static void cmd_start(char *name) {
    int sock = connect_server();
    if (sock < 0)
        return;
    char line[128];
    snprintf(line, sizeof(line), "{\"cmd\":\"start\",\"name\":\"%s\"}\n", name);
    ssize_t w = write(sock, line, strlen(line));
    (void)w;
    char buf[256];
    int n = read(sock, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        printf("server: %s", buf);
        if (strstr(buf, "\"ok\":true"))
            g_dev.ready = 1;
    }
    close(sock);
}

static void cmd_delete(char *name) {
    int sock = connect_server();
    if (sock < 0)
        return;
    char line[128];
    snprintf(line, sizeof(line), "{\"cmd\":\"delete\",\"name\":\"%s\"}\n", name);
    ssize_t w = write(sock, line, strlen(line));
    (void)w;
    char buf[256];
    int n = read(sock, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        printf("server: %s", buf);
    }
    close(sock);
}
static void cmd_reconnect(char *name) {
    int sock = connect_server();
    if (sock < 0)
        return;
    char line[160];
    snprintf(line, sizeof(line), "{\"cmd\":\"reconnect\",\"name\":\"%s\"}\n", name);
    ssize_t w = write(sock, line, strlen(line));
    (void)w;
    int fds[4];
    char json[512];
    int nfds = recv_fds_json(sock, fds, 4, json, sizeof(json));
    printf("server: %s", json);
    if (strstr(json, "\"ok\":true") && nfds >= 2) {
        g_dev.fd_vq = fds[0];
        g_dev.fd_data = fds[1];
        if (g_dev.vq_base)
            munmap(g_dev.vq_base, g_dev.vq_size);
        if (g_dev.data_base)
            munmap(g_dev.data_base, g_dev.data_size);
        size_t vq_sz = 0, data_sz = 0;
        unsigned dep = 0;
        if (strstr(json, "vq_size"))
            sscanf(strstr(json, "vq_size"), "vq_size\"%*[^0-9]%zu", &vq_sz);
        if (strstr(json, "data_size"))
            sscanf(strstr(json, "data_size"), "data_size\"%*[^0-9]%zu", &data_sz);
        if (strstr(json, "depth"))
            sscanf(strstr(json, "depth"), "depth\"%*[^0-9]%u", &dep);
        g_dev.vq_size = vq_sz;
        g_dev.data_size = data_sz;
        g_dev.depth = dep;
        g_dev.vq_base = mmap(NULL, vq_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_vq, 0);
        g_dev.data_base =
            mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_data, 0);
        map_header_and_sections();
        g_dev.ready = 1;
    }
    close(sock);
}

struct task_entry {
    uint32_t req_id;
    int is_write;
    uint64_t submit_ms;
    uint64_t offset;
    uint32_t length;
    char file[128];
    uint16_t head_desc;
    uint16_t resp_desc;
    int done;
};
static struct task_entry tasks[512];
static int task_count = 0; // 支持更多任务记录

static struct task_entry *task_add(uint32_t req_id) {
    if (task_count < 512) {
        tasks[task_count].req_id = req_id;
        tasks[task_count].done = 0;
        return &tasks[task_count++];
    }
    return NULL;
}

static void free_chain(uint16_t head) {
    /* 释放描述符链 (header->...->resp) */
    uint16_t cur = head;
    int hops = 0;
    while (1) {
        if (cur >= g_dev.depth) {
            fprintf(stderr, "[free_chain] cur=%u out of bounds\n", cur);
            break;
        }
        struct vring_desc *dsc = &g_dev.desc[cur];
        g_dev.desc_in_use[cur] = 0;
        if (!(dsc->flags & VRING_DESC_F_NEXT))
            break;
        cur = dsc->next;
        if (++hops > (int)g_dev.depth) {
            fprintf(stderr, "[free_chain] chain too long, possible loop\n");
            break;
        }
    }
}

/* 轮询 used ring 完成的请求，回写 READ 数据并释放描述符链 */
static void poll_completions(int print_all) {
    if (!g_dev.used || !g_dev.desc)
        return;
    while (g_dev.last_used != g_dev.used->idx) {
        uint16_t slot = g_dev.last_used % g_dev.depth;
        uint32_t head = g_dev.used->ring[slot].id;
        if (head >= g_dev.depth) {
            fprintf(stderr, "[poll_completions] used ring head=%u out of bounds\n", head);
            g_dev.last_used++;
            continue;
        }
        g_dev.last_used++;
        // find task by head desc->req_id
        struct vring_desc *hd = &g_dev.desc[head];
        struct vblk_req_header *rh =
            (struct vblk_req_header *)((char *)g_dev.data_base + hd->addr);
        for (int i = 0; i < task_count; i++) {
            if (tasks[i].req_id == rh->req_id && !tasks[i].done) {
                uint64_t now = now_ms();
                tasks[i].done = 1;
                uint64_t dur = now - tasks[i].submit_ms;
                printf("complete req=%u type=%s len=%u ms=%llu file=%s\n", tasks[i].req_id,
                       tasks[i].is_write ? "W" : "R", tasks[i].length,
                       (unsigned long long)dur, tasks[i].file);
                if (!tasks[i].is_write) { // 按偏移写入(避免覆盖)
                    FILE *fo = fopen(tasks[i].file, "r+b");
                    if (!fo)
                        fo = fopen(tasks[i].file, "wb+");
                    if (fo) {
                        // seek 到该请求的 offset
                        if (fseeko(fo, (off_t)tasks[i].offset, SEEK_SET) != 0) {
                            /* ignore */
                        }
                        uint16_t cur = head;
                        struct vring_desc *dc = &g_dev.desc[cur];
                        cur = dc->next;
                        size_t remain = tasks[i].length;
                        int hops = 0;
                        while (cur < g_dev.depth && remain) {
                            struct vring_desc *dsc = &g_dev.desc[cur];
                            size_t chunk = dsc->len;
                            if (chunk > remain)
                                chunk = remain;
                            fwrite((char *)g_dev.data_base + dsc->addr, 1, chunk, fo);
                            remain -= chunk;
                            if (!(dsc->flags & VRING_DESC_F_NEXT))
                                break;
                            cur = dsc->next;
                            if (++hops > (int)g_dev.depth) {
                                fprintf(stderr, "[poll_completions] read chain too long\n");
                                break;
                            }
                        }
                        fclose(fo);
                    } else {
                        perror("fopen read result");
                    }
                }
                free_chain(head);
                break;
            }
        }
    }
    if (print_all) {
        for (int i = 0; i < task_count; i++) {
            if (!tasks[i].done)
                printf("pending req=%u type=%s len=%u file=%s\n", tasks[i].req_id,
                       tasks[i].is_write ? "W" : "R", tasks[i].length, tasks[i].file);
        }
    }
    // 完成后尝试恢复 pending
    try_resume_pending();
}

/* 分配一组连续 (逻辑顺序) 描述符编号，失败回滚 */
static int alloc_descs(int need, uint16_t *indices) {
    int found = 0;
    if (need <= 0 || need > (int)g_dev.depth)
        return -1;
    int scanned = 0;
    uint16_t idx = alloc_cursor;
    while (scanned < (int)g_dev.depth && found < need) {
        if (!g_dev.desc_in_use[idx]) {
            g_dev.desc_in_use[idx] = 1;
            indices[found++] = idx;
        }
        idx = (idx + 1) % g_dev.depth;
        scanned++;
    }
    if (found < need) { // 回滚
        for (int i = 0; i < found; i++) {
            g_dev.desc_in_use[indices[i]] = 0;
        }
        return -1;
    }
    alloc_cursor = idx; // 更新游标
    return 0;
}

static int outstanding_tasks() {
    int c = 0;
    for (int i = 0; i < task_count; i++)
        if (!tasks[i].done)
            c++;
    return c;
}

/*
 * submit_one:
 *   将长度分片 (chunk) -> 构造 head + data* + resp 描述符链 -> 写入 avail
 *   同步模式阻塞直至完成；异步模式留待 poll_completions 回收
 */
static void submit_one(int is_write, const char *file, uint64_t offset, size_t length,
                       int async) {
    if (length == 0)
        return;
    size_t max_chunk = VBLK_MAX_DESC_DATA * (g_dev.depth - 2);
    if (max_chunk > VBLK_MAX_REQ_DATA)
        max_chunk = VBLK_MAX_REQ_DATA;
    size_t remaining = length;
    while (remaining) {
        size_t chunk = remaining;
        if (chunk > max_chunk)
            chunk = max_chunk;
        size_t data_desc = (chunk + VBLK_MAX_DESC_DATA - 1) / VBLK_MAX_DESC_DATA;
        int need = 2 + data_desc;
        int max_async = g_dev.depth / 4 ? g_dev.depth / 4 : 1;
        if (async && outstanding_tasks() >= max_async) {
            printf("busy (task limit)\n");
            break;
        }
        uint16_t idxs[64];
        if (alloc_descs(need, idxs) < 0) {
            if (async) {
                // 记录剩余部分为 pending
                for (int pi = 0; pi < 32; pi++)
                    if (!pendings[pi].used) {
                        pendings[pi].used = 1;
                        pendings[pi].is_write = is_write;
                        strncpy(pendings[pi].file, file, sizeof(pendings[pi].file) - 1);
                        pendings[pi].offset = offset;
                        pendings[pi].remaining = remaining;
                        printf("pend queued file=%s off=%llu remain=%zu\n", file,
                               (unsigned long long)offset, remaining);
                        break;
                    }
                break;
            }
            poll_completions(0);
            usleep(500);
            continue;
        }
        uint16_t head = idxs[0];
        uint16_t resp = idxs[need - 1];
        uint32_t req_id = g_req_id++;
        struct vblk_req_header *rh =
            (struct vblk_req_header *)((char *)g_dev.data_base + head * 4096);
        rh->type = is_write ? VBLK_REQ_WRITE : VBLK_REQ_READ;
        rh->offset = offset;
        rh->length = chunk;
        rh->req_id = req_id;
        g_dev.desc[head].addr = head * 4096;
        g_dev.desc[head].len = sizeof(*rh);
        g_dev.desc[head].flags = VRING_DESC_F_NEXT;
        g_dev.desc[head].next = idxs[1];
        FILE *wf = NULL;
        if (is_write) {
            wf = fopen(file, "rb");
            if (!wf) {
                perror("fopen");
                for (int k = 0; k < need; k++)
                    g_dev.desc_in_use[idxs[k]] = 0;
                return;
            }
            fseek(wf, (long)offset, SEEK_SET);
        }
        size_t left = chunk;
        for (size_t di = 0; di < data_desc; di++) {
            uint16_t didx = idxs[1 + di];
            struct vring_desc *dsc = &g_dev.desc[didx];
            size_t piece = left > VBLK_MAX_DESC_DATA ? VBLK_MAX_DESC_DATA : left;
            dsc->addr = didx * 4096;
            dsc->len = piece;
            dsc->flags = 0;
            dsc->next = 0;
            if (is_write) {
                size_t r = fread((char *)g_dev.data_base + dsc->addr, 1, piece, wf);
                if (r < piece)
                    memset((char *)g_dev.data_base + dsc->addr + r, 0, piece - r);
            }
            left -= piece;
            if (di + 1 == data_desc) {
                dsc->flags |= VRING_DESC_F_NEXT;
                dsc->next = resp;
            } else {
                dsc->flags |= VRING_DESC_F_NEXT;
                dsc->next = idxs[1 + di + 1];
            }
        }
        if (wf)
            fclose(wf);
        struct vblk_resp_header *resp_h =
            (struct vblk_resp_header *)((char *)g_dev.data_base + resp * 4096);
        memset(resp_h, 0, sizeof(*resp_h));
        g_dev.desc[resp].addr = resp * 4096;
        g_dev.desc[resp].len = sizeof(*resp_h);
        g_dev.desc[resp].flags = VRING_DESC_F_WRITE;
        g_dev.desc[resp].next = 0;
        uint16_t slot = g_dev.avail->idx % g_dev.depth;
        g_dev.avail->ring[slot] = head;
        __sync_synchronize();
        g_dev.avail->idx++;
        struct task_entry *te = task_add(req_id);
        if (te) {
            te->req_id = req_id;
            te->is_write = is_write;
            te->submit_ms = now_ms();
            te->offset = offset;
            te->length = chunk;
            strncpy(te->file, file, sizeof(te->file) - 1);
            te->head_desc = head;
            te->resp_desc = resp;
        }
        printf("submit req=%u type=%s len=%zu off=%llu%s%s\n", req_id, is_write ? "W" : "R",
               chunk, (unsigned long long)offset, async ? " (async)" : "",
               (remaining > chunk) ? " (more)" : "");
        if (!async) {
            while (g_dev.last_used == g_dev.used->idx) {
                poll_completions(0);
                usleep(200);
            }
            poll_completions(0);
        }
        remaining -= chunk;
        offset += chunk;
        // async 模式也尝试尽量塞满此次请求的所有分片，若队列忙则在上面 alloc_descs 失败处退出
        // 不在此处强制 break
    }
    if (remaining)
        printf("left %zu bytes not submitted (queue busy or async partial)\n", remaining);
}

static void cmd_write(const char *file, uint64_t offset, int async) { // file size auto
    if (!g_dev.ready || !g_dev.desc) {
        if (auto_attach_first_device() < 0) {
            puts("device not ready (create/start or reconnect first)");
            return;
        }
    }
    if (g_dev.depth < 4) {
        puts("queue depth too small or uninitialized");
        return;
    }
    FILE *f = fopen(file, "rb");
    if (!f) {
        perror("fopen");
        return;
    }
    fseek(f, 0, SEEK_END);
    size_t sz = ftell(f);
    fclose(f);
    if (sz % 512 || offset % 512) {
        puts("alignment 512 required");
        return;
    }
    submit_one(1, file, offset, sz, async);
}
// (已不使用的扩展函数保留占位，后续可实现带长度写入)
// safer version with device readiness check
static void cmd_read_safe(const char *file, uint64_t offset, size_t length, int async) {
    if (!g_dev.ready || !g_dev.desc) {
        if (auto_attach_first_device() < 0) {
            puts("device not ready (create/start or reconnect first)");
            return;
        }
    }
    if (g_dev.depth < 4) {
        puts("queue depth too small or uninitialized");
        return;
    }
    if (length % 512 || offset % 512) {
        puts("alignment 512 required");
        return;
    }
    submit_one(0, file, offset, length, async);
}
static void cmd_status() {
    poll_completions(0);
    for (int i = 0; i < task_count; i++)
        if (!tasks[i].done)
            printf("pending req=%u type=%s len=%u file=%s\n", tasks[i].req_id,
                   tasks[i].is_write ? "W" : "R", tasks[i].length, tasks[i].file);
}
static void cmd_status_server() {
    int sock = connect_server();
    if (sock < 0)
        return;
    char line[64] = "{\"cmd\":\"status\"}\n";
    ssize_t w = write(sock, line, strlen(line));
    (void)w;
    char buf[1024];
    int n = read(sock, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        printf("server: %s\n", buf);
    }
    close(sock);
}


/* 交互式 REPL 循环 */
static void repl() {
    char line[256];
    while (1) {
        // poll async completions opportunistically
        if (g_dev.ready)
            poll_completions(0);
        printf("vblk> ");
        fflush(stdout);
        if (!fgets(line, sizeof(line), stdin))
            break;
        if (line[0] == '\n')
            continue;
        if (strncmp(line, "quit", 4) == 0)
            break;
        if (strncmp(line, "create", 6) == 0) {
            char name[64];
            size_t size;
            unsigned depth;
            if (sscanf(line, "create %63s %zu %u", name, &size, &depth) == 3)
                cmd_create(name, size, depth);
            else
                puts("usage: create <name> <size_bytes> <depth>");
            continue;
        }
        if (strncmp(line, "start", 5) == 0) {
            char name[64];
            if (sscanf(line, "start %63s", name) == 1)
                cmd_start(name);
            else
                puts("usage: start <name>");
            continue;
        }
        if (strncmp(line, "write", 5) == 0) {
            char file[128];
            unsigned long off;
            char mode[16] = {0};
            if (sscanf(line, "write %127s %lu %15s", file, &off, mode) >= 2) {
                int async = strcmp(mode, "async") == 0;
                cmd_write(file, off, async);
            } else
                puts("usage: write <file> <offset> [async]");
            continue;
        }
        if (strncmp(line, "read", 4) == 0) {
            char file[128];
            unsigned long off, len;
            char mode[16] = {0};
            if (sscanf(line, "read %127s %lu %lu %15s", file, &off, &len, mode) >= 3) {
                int async = strcmp(mode, "async") == 0;
                cmd_read_safe(file, off, len, async);
            } else
                puts("usage: read <outfile> <offset> <len> [async]");
            continue;
        }
        if (strncmp(line, "status", 6) == 0) {
            cmd_status();
            continue;
        }
        if (strncmp(line, "sstatus", 7) == 0) {
            cmd_status_server();
            continue;
        }
        if (strncmp(line, "delete", 6) == 0) {
            char name[64];
            if (sscanf(line, "delete %63s", name) == 1)
                cmd_delete(name);
            else
                puts("usage: delete <name>");
            continue;
        }
        if (strncmp(line, "reconnect", 9) == 0) {
            char name[64];
            if (sscanf(line, "reconnect %63s", name) == 1)
                cmd_reconnect(name);
            else
                puts("usage: reconnect <name>");
            continue;
        }
        puts("unknown command");
    }
}

/* 尝试重新提交挂起的异步分片请求 */
static void try_resume_pending() {
    if (!g_dev.ready)
        return;
    for (int pi = 0; pi < 32; pi++) {
        if (!pendings[pi].used)
            continue;
        size_t remaining = pendings[pi].remaining;
        uint64_t offset = pendings[pi].offset;
        int is_write = pendings[pi].is_write;
        const char *file = pendings[pi].file;
        size_t max_chunk = VBLK_MAX_DESC_DATA * (g_dev.depth - 2);
        if (max_chunk > VBLK_MAX_REQ_DATA)
            max_chunk = VBLK_MAX_REQ_DATA;
        int progressed = 0;
        int max_async = g_dev.depth / 4 ? g_dev.depth / 4 : 1;
        while (remaining && outstanding_tasks() < max_async) {
            size_t chunk = remaining;
            if (chunk > max_chunk)
                chunk = max_chunk;
            size_t data_desc = (chunk + VBLK_MAX_DESC_DATA - 1) / VBLK_MAX_DESC_DATA;
            int need = 2 + data_desc;
            uint16_t idxs[64];
            if (alloc_descs(need, idxs) < 0)
                break;
            uint16_t head = idxs[0], resp = idxs[need - 1];
            uint32_t req_id = g_req_id++;
            struct vblk_req_header *rh = (struct vblk_req_header *)((char *)g_dev.data_base +
                                                                     head * 4096);
            rh->type = is_write ? VBLK_REQ_WRITE : VBLK_REQ_READ;
            rh->offset = offset;
            rh->length = chunk;
            rh->req_id = req_id;
            g_dev.desc[head].addr = head * 4096;
            g_dev.desc[head].len = sizeof(*rh);
            g_dev.desc[head].flags = VRING_DESC_F_NEXT;
            g_dev.desc[head].next = idxs[1];
            FILE *wf = NULL;
            if (is_write) {
                wf = fopen(file, "rb");
                if (!wf) {
                    perror("fopen");
                    for (int k = 0; k < need; k++)
                        g_dev.desc_in_use[idxs[k]] = 0;
                    break;
                }
                fseek(wf, (long)offset, SEEK_SET);
            }
            size_t left = chunk;
            for (size_t di = 0; di < data_desc; di++) {
                uint16_t didx = idxs[1 + di];
                struct vring_desc *dsc = &g_dev.desc[didx];
                size_t piece = left > VBLK_MAX_DESC_DATA ? VBLK_MAX_DESC_DATA : left;
                dsc->addr = didx * 4096;
                dsc->len = piece;
                dsc->flags = 0;
                dsc->next = 0;
                if (is_write) {
                    size_t r = fread((char *)g_dev.data_base + dsc->addr, 1, piece, wf);
                    if (r < piece)
                        memset((char *)g_dev.data_base + dsc->addr + r, 0, piece - r);
                }
                left -= piece;
                if (di + 1 == data_desc) {
                    dsc->flags |= VRING_DESC_F_NEXT;
                    dsc->next = resp;
                } else {
                    dsc->flags |= VRING_DESC_F_NEXT;
                    dsc->next = idxs[1 + di + 1];
                }
            }
            if (wf)
                fclose(wf);
            struct vblk_resp_header *resp_h =
                (struct vblk_resp_header *)((char *)g_dev.data_base + resp * 4096);
            memset(resp_h, 0, sizeof(*resp_h));
            g_dev.desc[resp].addr = resp * 4096;
            g_dev.desc[resp].len = sizeof(*resp_h);
            g_dev.desc[resp].flags = VRING_DESC_F_WRITE;
            g_dev.desc[resp].next = 0;
            uint16_t slot = g_dev.avail->idx % g_dev.depth;
            g_dev.avail->ring[slot] = head;
            __sync_synchronize();
            g_dev.avail->idx++;
            struct task_entry *te = task_add(req_id);
            if (te) {
                te->req_id = req_id;
                te->is_write = is_write;
                te->submit_ms = now_ms();
                te->offset = offset;
                te->length = chunk;
                strncpy(te->file, file, sizeof(te->file) - 1);
                te->head_desc = head;
                te->resp_desc = resp;
            }
            printf("resume submit req=%u file=%s off=%llu len=%zu remain_before=%zu\n",
                   req_id, file, (unsigned long long)offset, chunk, remaining);
            offset += chunk;
            remaining -= chunk;
            progressed = 1;
        }
        if (remaining == 0) {
            pendings[pi].used = 0;
        } else {
            pendings[pi].offset = offset;
            pendings[pi].remaining = remaining;
            if (progressed)
                printf("pending left file=%s off=%llu remain=%zu\n", file,
                       (unsigned long long)offset, remaining);
        }
    }
}

int main() {
    printf("Interactive vblk CLI. Commands: create name size depth | start name | quit\n");
    repl();
    // 退出前做一次异步完成排空，最多等待 2 秒
    if (g_dev.ready && g_dev.used) {
        uint64_t start = now_ms();
        while (now_ms() - start < 5000) {
            if (g_dev.last_used == g_dev.used->idx)
                break;
            poll_completions(0);
            usleep(1000);
        }
        // 最后一轮
        poll_completions(0);
    }
    return 0;
}

// Auto attach definition moved here after needed helpers
static int auto_attach_first_device() {
    if (auto_attached_once)
        return -1;
    auto_attached_once = 1;
    int sock = connect_server();
    if (sock < 0)
        return -1;
    const char *req = "{\"cmd\":\"status\"}\n";
    if (write(sock, req, strlen(req)) < 0) {
        close(sock);
        return -1;
    }
    char buf[2048];
    int n = read(sock, buf, sizeof(buf) - 1);
    close(sock);
    if (n <= 0)
        return -1;
    buf[n] = 0;
    char *p = strstr(buf, "\"name\":\"");
    if (!p)
        return -1;
    p += 9;
    char name[64] = {0};
    int i = 0;
    while (*p && *p != '"' && i < 63) {
        name[i++] = *p++;
    }
    if (i == 0)
        return -1;
    int rsock = connect_server();
    if (rsock < 0)
        return -1;
    char line[160];
    snprintf(line, sizeof(line), "{\"cmd\":\"reconnect\",\"name\":\"%s\"}\n", name);
    if (write(rsock, line, strlen(line)) < 0) {
        close(rsock);
        return -1;
    }
    int fds[4];
    char json[512];
    int nfds = recv_fds_json(rsock, fds, 4, json, sizeof(json));
    close(rsock);
    if (strstr(json, "\"ok\":true") && nfds >= 2) {
        memset(&g_dev, 0, sizeof(g_dev));
        snprintf(g_dev.name, sizeof(g_dev.name), "%s", name);
        g_dev.fd_vq = fds[0];
        g_dev.fd_data = fds[1];
        size_t vq_sz = 0, data_sz = 0;
        unsigned dep = 0;
        if (strstr(json, "vq_size"))
            sscanf(strstr(json, "vq_size"), "vq_size\"%*[^0-9]%zu", &vq_sz);
        if (strstr(json, "data_size"))
            sscanf(strstr(json, "data_size"), "data_size\"%*[^0-9]%zu", &data_sz);
        if (strstr(json, "depth"))
            sscanf(strstr(json, "depth"), "depth\"%*[^0-9]%u", &dep);
        g_dev.vq_size = vq_sz;
        g_dev.data_size = data_sz;
        g_dev.depth = dep;
        g_dev.vq_base = mmap(NULL, vq_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_vq, 0);
        g_dev.data_base =
            mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, g_dev.fd_data, 0);
        map_header_and_sections();
        g_dev.ready = 1;
        fprintf(stderr, "[auto_attach] attached device %s depth=%u\n", g_dev.name, g_dev.depth);
        return 0;
    }
    return -1;
}
