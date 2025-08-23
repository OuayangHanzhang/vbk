/*
 * vblk 长连接 CLI
 * --------------------------------------------------
 * 职责:
 *  1. 通过单一长连接 Unix 域套接字 (/tmp/vblk.sock) 发送管理命令 (create/start/reconnect/delete/status)
 *  2. 为每个设备维护会话 (session_dev) : 映射 vring 与 data 共享内存, 跟踪队列使用, 保存重连 token
 *  3. 组装 & 提交块设备读写请求 (支持分片 + 同步/异步) -> avail -> 服务端处理 -> used -> poll_dev 回收
 *  4. 自适应节流: 通过 pending_requests 与 client_limit 控制本地并发, 避免 desc 紧缺导致忙等
 *  5. 重连: 依赖 token 恢复共享内存映射, 同步 used 进度防止重复消费
 *  6. 任务跟踪: tasks[] 保存尚未完成请求, 完成打印耗时信息
 *
 * 关键数据链路:
 *   submit_rw (构造 head+data*+resp 描述符链) -> 更新 avail -> 服务端放入 used -> poll_dev 消费 & 释放描述符
 *
 * 注意:
 *   - 偏移/长度/文件大小需 512B 对齐
 *   - 单请求数据 <= VBLK_MAX_REQ_DATA (内部再按 VBLK_MAX_DESC_DATA 分片)
 *   - 描述符消耗: head + ceil(chunk / MAX_DESC_DATA) + resp
 *   - last_used 仅在客户端跟踪已消费的 used->idx 进度
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdbool.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <errno.h>
#include "../common/protocol.h"
#include "../common/util.h"

#define SOCK_PATH "/tmp/vblk.sock"

/*
 * session_dev: 客户端维护的单设备上下文
 *  name             设备名
 *  fd_vq/fd_data    服务器传回的共享内存 FD (vring 区 + data 区)
 *  vq_base/data_base 对应 mmap 基址
 *  vq_size/data_size 映射大小
 *  depth            队列深度 (= 描述符数量)
 *  ready            是否已 start (可提交 IO)
 *  hdr/desc/avail/used 指向共享 vring 结构
 *  last_used        已消费的 used->idx 进度 (客户端本地游标)
 *  desc_in_use      本地位图: 1=已占用描述符 (不与服务端共享)
 *  alloc_cursor     环形分配游标, 减少遍历成本
 *  req_id_base      递增请求 ID (此文件也用全局 g_global_req_id)
 *  token            重连 token (同时保存到 .vblk_token_<name>)
 *  client_limit     当前允许的最大未完成请求 (自适应调整)
 *  pending_requests 当前未完成请求计数
 *  last_check_ms    上一轮节流评估时间
 *  recent_busy_count 最近窗口内 desc 紧缺(分配失败)次数
 */
struct session_dev {
    char name[64]; int fd_vq; int fd_data; void *vq_base; void *data_base; size_t vq_size; size_t data_size; unsigned depth; int ready; struct vblk_vring_header *hdr; struct vring_desc *desc; struct vring_avail *avail; struct vring_used *used; uint16_t last_used; uint8_t *desc_in_use; uint16_t alloc_cursor; uint32_t req_id_base; char token[64]; 
    uint32_t client_limit; uint32_t pending_requests; uint64_t last_check_ms; uint32_t recent_busy_count; 
};

/* 任务追踪: 用于完成日志与异步状态查询 */
struct task_entry { uint32_t req_id; int is_write; int is_async; uint64_t submit_ms; uint64_t offset; uint32_t length; char file[128]; uint16_t head_desc; uint16_t resp_desc; int done; struct session_dev *dev; };

/* 全局设备列表 & 当前活动设备 (use 命令切换) */
static struct session_dev g_devs[16]; 
static int g_dev_count = 0; 
static struct session_dev *g_cur = NULL;
static struct task_entry tasks[1024]; 
static int task_count = 0;

/* 长连接套接字 (所有管理命令复用) */
static int g_persistent_sock = -1;
static int g_connected = 0;
/* 异步日志总开关：设置环境变量 VBLK_ASYNC_LOG=0 可关闭 */
static int g_log_async = 1;

/*
 * drain_all: 在重连或退出前等待未完成请求 (最多 max_ms 毫秒)
 */
static void poll_all(); // 前向声明
static void drain_all(int max_ms){
    uint64_t start = now_ms();
    while (now_ms() - start < (uint64_t)max_ms){
        int pending = 0;
        for(int i=0;i<task_count;i++) if(!tasks[i].done) pending++;
        if(pending==0) break;
        poll_all();
        usleep(1000);
    }
}

/* 连接管理: 保持单一持久连接, 若断开按需重建 */
static int connect_persistent() {
    if (g_persistent_sock >= 0 && g_connected) {
        return g_persistent_sock;  // 复用现有连接
    }
    
    // 建立新连接
    if (g_persistent_sock >= 0) {
        close(g_persistent_sock);
    }
    
    g_persistent_sock = socket(AF_UNIX, SOCK_STREAM, 0);
    if (g_persistent_sock < 0) {
        perror("socket");
        return -1;
    }
    
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);
    
    if (connect(g_persistent_sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("connect");
        close(g_persistent_sock);
        g_persistent_sock = -1;
        g_connected = 0;
        return -1;
    }
    
    g_connected = 1;
    printf("[长连接] 已连接到服务器\n");
    return g_persistent_sock;
}

static void disconnect_persistent() {
    if (g_persistent_sock >= 0) {
        close(g_persistent_sock);
        g_persistent_sock = -1;
    }
    g_connected = 0;
    printf("[长连接] 已断开连接\n");
}

/* send_command: 发送纯 JSON 命令并读取响应文本 (不接收 FD) */
static int send_command(const char *cmd, char *response, size_t resp_size) {
    int sock = connect_persistent();
    if (sock < 0) return -1;
    
    printf("[发送] %s", cmd);
    
    if (write(sock, cmd, strlen(cmd)) < 0) {
        perror("write command");
        g_connected = 0;  // 标记连接断开
        return -1;
    }
    // 设置接收超时，避免无响应时长期阻塞
    struct timeval tv = {3, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    ssize_t n = read(sock, response, resp_size - 1);
    if (n <= 0) {
        if (n == 0) {
            printf("[长连接] 服务器关闭了连接\n");
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                printf("[错误] 等待服务器响应超时\n");
            } else {
                perror("read response");
            }
        }
        g_connected = 0;
        return -1;
    }
    
    response[n] = 0;
    return 0;
}

/* recv_fds_json_persistent: 通过 recvmsg 接收 JSON + 若干 FD (SCM_RIGHTS) */
static int recv_fds_json_persistent(int *fds, int maxfds, char *json, size_t jsonsz) {
    int sock = connect_persistent();
    if (sock < 0) return -1;

    // 设置接收超时，避免永久阻塞
    struct timeval tv = {3, 0};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    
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
    if (n <= 0) {
        if (n == 0) {
            printf("[长连接] 服务器关闭了连接\n");
        } else {
            perror("recvmsg");
        }
        g_connected = 0;
        return -1;
    }
    
    json[n] = 0;
    
    int nf = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            nf = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            if (nf > maxfds) nf = maxfds;
            memcpy(fds, CMSG_DATA(c), sizeof(int) * nf);
        }
    }
    return nf;
}

/* 设备管理辅助函数 */
static struct session_dev* find_dev(const char *name) {
    for (int i = 0; i < g_dev_count; i++) 
        if (strcmp(g_devs[i].name, name) == 0) 
            return &g_devs[i];
    return NULL;
}

static struct session_dev* add_dev(struct session_dev *tmp) {
    if (g_dev_count >= 16) return NULL;
    g_devs[g_dev_count] = *tmp;
    return &g_devs[g_dev_count++];
}

static void remove_dev_idx(int idx) {
    if (idx < 0 || idx >= g_dev_count) return;
    struct session_dev *d = &g_devs[idx];
    if (d->vq_base) munmap(d->vq_base, d->vq_size);
    if (d->data_base) munmap(d->data_base, d->data_size);
    if (d->fd_vq > 0) close(d->fd_vq);
    if (d->fd_data > 0) close(d->fd_data);
    for (int j = idx + 1; j < g_dev_count; j++) g_devs[j - 1] = g_devs[j];
    g_dev_count--;
    if (g_cur && (g_cur == d)) g_cur = (g_dev_count > 0) ? &g_devs[0] : NULL;
}

static void remove_dev_name(const char *name) {
    for (int i = 0; i < g_dev_count; i++) 
        if (strcmp(g_devs[i].name, name) == 0) {
            remove_dev_idx(i);
            break;
        }
}

/*
 * map_sections:
 *   使用 header 中偏移建立 desc/avail/used 指针, 重置本地位图与节流参数
 */
static void map_sections(struct session_dev *d) {
    if (!d->vq_base) return;
    d->hdr = (struct vblk_vring_header*)d->vq_base;
    if (d->hdr->magic != VBLK_VRING_MAGIC) {
        fprintf(stderr, "bad magic\n");
        return;
    }
    d->depth = d->hdr->depth;
    d->desc = (struct vring_desc*)((char*)d->vq_base + d->hdr->desc_off);
    d->avail = (struct vring_avail*)((char*)d->vq_base + d->hdr->avail_off);
    d->used = (struct vring_used*)((char*)d->vq_base + d->hdr->used_off);
    d->last_used = 0;
    if (d->desc_in_use) free(d->desc_in_use);
    d->desc_in_use = calloc(d->depth, 1);
    d->alloc_cursor = 0;
    // 初始化客户端自适应节流
    d->client_limit = d->depth / 4;  // 初始限制为队列深度的1/4
    d->pending_requests = 0;
    d->last_check_ms = now_ms();
    d->recent_busy_count = 0;
}

/* 任务管理 */
static struct task_entry* add_task(uint32_t req_id) {
    if (task_count >= 1024) return NULL;
    tasks[task_count].req_id = req_id;
    tasks[task_count].done = 0;
    return &tasks[task_count++];
}

static void complete_task(uint32_t req_id) {
    for (int i = 0; i < task_count; i++) {
        if (tasks[i].req_id == req_id && !tasks[i].done) {
            tasks[i].done = 1;
            break;
        }
    }
}

/*
 * poll_dev:
 *   遍历 used ring 中未消费的元素 -> 匹配任务 -> (READ) 写出文件 -> 释放描述符链
 *   计算并打印耗时信息
 */
static void poll_dev(struct session_dev *d) {
    if (!d || !d->ready) return;
    while (d->last_used != d->used->idx) {
        uint16_t slot = d->last_used % d->depth;
        struct vring_used_elem *ue = &d->used->ring[slot];
        uint16_t head = ue->id;

        // 定位响应描述符(带 WRITE 标记的那个)。
        uint16_t resp_desc = d->depth; // 默认无效
        uint16_t cur = d->desc[head].next; // 跳过请求头
        while (cur < d->depth) {
            struct vring_desc *curd = &d->desc[cur];
            if (curd->flags & VRING_DESC_F_WRITE) { resp_desc = cur; break; }
            if (!(curd->flags & VRING_DESC_F_NEXT)) break; // 没有后继且未找到WRITE
            cur = curd->next;
        }
        if (resp_desc == d->depth) {
            // 未找到WRITE，可能链只有 head+resp 或意外。尝试把最后一个看成响应。
            resp_desc = cur < d->depth ? cur : head; // 兜底
        }

        struct vblk_resp_header *resp = (struct vblk_resp_header*)((char*)d->data_base + d->desc[resp_desc].addr);
        uint32_t req_id = resp->req_id;

        // 查找对应任务
        struct task_entry *task = NULL;
        for (int i = 0; i < task_count; i++) {
            if (tasks[i].req_id == req_id && !tasks[i].done) { task = &tasks[i]; break; }
        }

        // 读取: 把链中所有数据描述符写入文件 (按任务起始 offset + 当前块内偏移)
        if (task && !task->is_write && resp->status == 0) {
            uint16_t data_desc = d->desc[head].next; // 第一块数据
            FILE *outf = fopen(task->file, "r+b");
            if (!outf) outf = fopen(task->file, "wb+");
            if (outf) {
                size_t cur_off = 0;
                while (data_desc < d->depth && data_desc != resp_desc) {
                    struct vring_desc *dd = &d->desc[data_desc];
                    size_t want = dd->len;
                    if (fseek(outf, (long)(task->offset + cur_off), SEEK_SET) != 0) break;
                    fwrite((char*)d->data_base + dd->addr, 1, want, outf);
                    cur_off += want;
                    if (!(dd->flags & VRING_DESC_F_NEXT)) break; // 链尾
                    data_desc = dd->next;
                }
                fclose(outf);
            }
        }

        // 释放描述符链 (包含所有直到没有 NEXT 的描述符)
        struct vring_desc *dc = &d->desc[head];
        while (1) {
            d->desc_in_use[dc - d->desc] = 0;
            if (!(dc->flags & VRING_DESC_F_NEXT)) break;
            dc = &d->desc[dc->next];
        }

        if (d->pending_requests > 0) d->pending_requests--;

        uint64_t finish_ms = now_ms();
        uint64_t submit_ms = task ? task->submit_ms : 0;
        char submit_buf[40] = "-"; char finish_buf[40] = "-";
        if (submit_ms) {
            time_t ssec = submit_ms / 1000ULL; int sms = (int)(submit_ms % 1000ULL);
            struct tm stm; localtime_r(&ssec, &stm);
            snprintf(submit_buf, sizeof(submit_buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                     stm.tm_year+1900, stm.tm_mon+1, stm.tm_mday,
                     stm.tm_hour, stm.tm_min, stm.tm_sec, sms);
        }
        if (finish_ms) {
            time_t fsec = finish_ms / 1000ULL; int fms = (int)(finish_ms % 1000ULL);
            struct tm ftm; localtime_r(&fsec, &ftm);
            snprintf(finish_buf, sizeof(finish_buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d",
                     ftm.tm_year+1900, ftm.tm_mon+1, ftm.tm_mday,
                     ftm.tm_hour, ftm.tm_min, ftm.tm_sec, fms);
        }
        uint64_t dur = (submit_ms && finish_ms >= submit_ms) ? (finish_ms - submit_ms) : 0;
        complete_task(req_id);
        if (task) {
            if (task->is_async && g_log_async) {
                printf("[异步完成] id=%u 类型=%s 长度=%u 提交=%s 完成=%s 耗时=%" PRIu64 "ms 状态=%u (last_used=%u used_idx=%u)\n",
                       req_id, task->is_write ? "写" : "读", resp->length,
                       submit_buf, finish_buf, dur, resp->status, d->last_used, d->used->idx);
            } else {
                printf("请求完成: id=%u 类型=%s 长度=%u 提交=%s 完成=%s 耗时=%" PRIu64 "ms 状态=%u\n",
                       req_id, task->is_write ? "写" : "读", resp->length,
                       submit_buf, finish_buf, dur, resp->status);
            }
        } else {
            printf("请求完成: id=%u 长度=%u 完成=%s 状态=%u\n",
                   req_id, resp->length, finish_buf, resp->status);
        }

        d->last_used++;
    }
}

static void poll_all() {
    for (int i = 0; i < g_dev_count; i++) {
        if (g_devs[i].ready) poll_dev(&g_devs[i]);
    }
}

/* 命令处理 (长连接) */
static void cmd_create(const char *name, size_t size, unsigned depth) {
    int sock = connect_persistent();
    if (sock < 0) return;
    
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"create\",\"name\":\"%s\",\"size\":%zu,\"queue_depth\":%u}\n", name, size, depth);
    
    printf("[发送] %s", cmd);
    if (write(sock, cmd, strlen(cmd)) < 0) {
        perror("write command");
        g_connected = 0;
        return;
    }
    
    int fds[4];
    char json[512];
    int nf = recv_fds_json_persistent(fds, 4, json, sizeof(json));
    printf("[响应] %s", json);
    
    if (strstr(json, "\"ok\":true") && nf >= 2) {
        struct session_dev tmp = {0};
        snprintf(tmp.name, sizeof(tmp.name), "%s", name);
        tmp.fd_vq = fds[0];
        tmp.fd_data = fds[1];
        size_t vq_sz = 0, data_sz = 0;
        unsigned dep = depth;
        
        if (strstr(json, "vq_size")) sscanf(strstr(json, "vq_size"), "vq_size\"%*[^0-9]%zu", &vq_sz);
        if (strstr(json, "data_size")) sscanf(strstr(json, "data_size"), "data_size\"%*[^0-9]%zu", &data_sz);
        if (strstr(json, "depth")) sscanf(strstr(json, "depth"), "depth\"%*[^0-9]%u", &dep);
        
        tmp.vq_size = vq_sz;
        tmp.data_size = data_sz;
        tmp.depth = dep;
        
        char *ptok = strstr(json, "\"token\"");
        if (ptok) {
            if (sscanf(ptok, "\"token\"%*[^\"]\"%63[^\"]", tmp.token) == 1) {
                printf("已保存令牌: %s\n", tmp.token);
                
                // 持久化token到文件
                char token_file[128];
                snprintf(token_file, sizeof(token_file), ".vblk_token_%s", name);
                FILE *tf = fopen(token_file, "w");
                if (tf) {
                    fprintf(tf, "%s\n", tmp.token);
                    fclose(tf);
                }
            }
        }
        
        tmp.vq_base = mmap(NULL, vq_sz, PROT_READ | PROT_WRITE, MAP_SHARED, tmp.fd_vq, 0);
        tmp.data_base = mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, tmp.fd_data, 0);
        map_sections(&tmp);
        struct session_dev *nd = add_dev(&tmp);
        g_cur = nd;
        printf("已映射设备 %s (深度=%u)\n", nd->name, nd->depth);
    }
}

static void cmd_start(const char *name) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"start\",\"name\":\"%s\"}\n", name);
    
    char response[512];
    if (send_command(cmd, response, sizeof(response)) < 0) {
        printf("启动设备失败: 连接错误\n");
        return;
    }
    
    printf("[响应] %s", response);
    
    struct session_dev *d = find_dev(name);
    if (d && strstr(response, "\"ok\":true")) {
        d->ready = 1;
        printf("设备 %s 已就绪\n", name);
    }
}

/*
 * cmd_reconnect:
 *   通过 token 重新获取共享内存 FD 并建立映射, 同步 last_used 防止重复消费
 */
static void cmd_reconnect(const char *name) {
    // 重连前尽量排空已有请求，避免丢失完成日志
    drain_all(500);
    // 加载保存的token
    char token_file[128];
    snprintf(token_file, sizeof(token_file), ".vblk_token_%s", name);
    FILE *tf = fopen(token_file, "r");
    if (!tf) {
        printf("错误：未找到设备 %s 的令牌文件\n", name);
        return;
    }
    
    char token[64];
    if (!fgets(token, sizeof(token), tf)) {
        printf("错误：读取令牌失败\n");
        fclose(tf);
        return;
    }
    fclose(tf);
    
    // 去除换行符
    char *nl = strchr(token, '\n');
    if (nl) *nl = 0;
    
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"reconnect\",\"name\":\"%s\",\"token\":\"%s\"}\n", name, token);
    if (connect_persistent() < 0) return; // 确保已连接
    printf("[发送] %s", cmd);
    if (write(g_persistent_sock, cmd, strlen(cmd)) < 0) {
        perror("write reconnect");
        g_connected = 0;
        return;
    }

    int fds[4];
    char json[512];
    int nf = recv_fds_json_persistent(fds, 4, json, sizeof(json));
    printf("[响应] %s", json);
    
    if (strstr(json, "\"ok\":true") && nf >= 2) {
        // 先清除旧的设备实例
        remove_dev_name(name);
        
        struct session_dev tmp = {0};
        snprintf(tmp.name, sizeof(tmp.name), "%s", name);
        strcpy(tmp.token, token);
        tmp.fd_vq = fds[0];
        tmp.fd_data = fds[1];
        tmp.ready = 1;
        
        size_t vq_sz = 0, data_sz = 0;
        unsigned dep = 0;
        uint16_t last_used_idx = 0;
        
        if (strstr(json, "vq_size")) sscanf(strstr(json, "vq_size"), "vq_size\"%*[^0-9]%zu", &vq_sz);
        if (strstr(json, "data_size")) sscanf(strstr(json, "data_size"), "data_size\"%*[^0-9]%zu", &data_sz);
        if (strstr(json, "depth")) sscanf(strstr(json, "depth"), "depth\"%*[^0-9]%u", &dep);
        if (strstr(json, "last_used")) sscanf(strstr(json, "last_used"), "last_used\"%*[^0-9]%hu", &last_used_idx);
        
        tmp.vq_size = vq_sz;
        tmp.data_size = data_sz;
        tmp.depth = dep;
        
        tmp.vq_base = mmap(NULL, vq_sz, PROT_READ | PROT_WRITE, MAP_SHARED, tmp.fd_vq, 0);
        tmp.data_base = mmap(NULL, data_sz, PROT_READ | PROT_WRITE, MAP_SHARED, tmp.fd_data, 0);
        map_sections(&tmp);
        tmp.last_used = last_used_idx;
        // 同步本地 last_used 到当前 used->idx，避免重复消费历史 used entries
        if (tmp.used) {
            uint16_t used_idx = tmp.used->idx;
            if (used_idx > tmp.last_used) {
                // 服务器返回的 last_used 可能未包含最新 used->idx，直接取 used->idx 更保险
                tmp.last_used = used_idx;
            }
        }
        
        struct session_dev *nd = add_dev(&tmp);
        g_cur = nd;
        printf("设备 %s 重连成功！(深度=%u 上次使用=%u)\n", nd->name, nd->depth, nd->last_used);
    }
}

static void cmd_delete(const char *name) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "{\"cmd\":\"delete\",\"name\":\"%s\"}\n", name);
    
    char response[512];
    if (send_command(cmd, response, sizeof(response)) < 0) {
        printf("删除设备失败: 连接错误\n");
        return;
    }
    
    printf("[响应] %s", response);
    
    if (strstr(response, "\"ok\":true")) {
        remove_dev_name(name);
        printf("设备 %s 已删除\n", name);
    }
}

static void cmd_use(const char *name) {
    struct session_dev *d = find_dev(name);
    if (d) {
        g_cur = d;
        printf("已切换到设备: %s\n", name);
    } else {
        printf("错误：设备未找到\n");
    }
}

static void cmd_devices() {
    if (g_dev_count == 0) {
        puts("当前无设备。使用 'create' 命令创建设备。");
    } else {
        printf("设备列表 (%d个):\n", g_dev_count);
        for (int i = 0; i < g_dev_count; i++) {
            printf("  [%d] %s%s (深度=%u 状态=%s)\n", 
                   i, g_devs[i].name, 
                   (g_cur == &g_devs[i]) ? " *当前*" : "", 
                   g_devs[i].depth, 
                   g_devs[i].ready ? "就绪" : "未就绪");
        }
    }
}

/* ================= I/O 提交实现 ================= */
/* alloc_desc: 简单环形扫描分配 1 个可用描述符, 失败返回 UINT16_MAX */
static uint16_t alloc_desc(struct session_dev *d) {
    for (unsigned tries = 0; tries < d->depth; tries++) {
        uint16_t idx = d->alloc_cursor % d->depth;
        d->alloc_cursor++;
        if (!d->desc_in_use[idx]) {
            d->desc_in_use[idx] = 1;
            return idx;
        }
    }
    return UINT16_MAX;  // 分配失败
}

static uint32_t g_global_req_id = 1; // 全局递增请求ID

/*
 * submit_rw:
 *   1. 将 length 按协议上限 / 描述符可用数拆分为多个 chunk
 *   2. 为每个 chunk 构造: head(req_header) -> data_desc(s) -> resp(resp_header)
 *   3. 写请求: 从文件按 processed 偏移读取填充 data desc
 *   4. avail->ring[...] = head; 内存屏障后 idx++ 提交
 *   5. 同步模式: 等待 used 推进; 异步模式: 立即返回, 轮询由主循环触发
 *   6. 自适应节流: pending_requests 与 client_limit 控制并发
 */
static void submit_rw(struct session_dev *d, int is_write, const char *file, uint64_t offset, size_t length, int async) {
    if (!d || !d->ready) {
        printf("错误：当前无就绪设备\n");
        return;
    }
    
    size_t remaining = length;
    size_t processed = 0; // 已处理的数据量，用于写入时正确偏移文件
    FILE *wf_total = NULL;
    if (is_write) {
        wf_total = fopen(file, "rb");
        if (!wf_total) { perror("打开文件失败"); return; }
    }
    
    while (remaining > 0) {
        // 理论上单请求最大不超过协议限制
        size_t chunk = remaining > VBLK_MAX_REQ_DATA ? VBLK_MAX_REQ_DATA : remaining;
        // 受限于可用描述符数量: head + resp + data_parts
        size_t max_chunk_by_desc = VBLK_MAX_DESC_DATA * (d->depth - 2);
        if (max_chunk_by_desc > VBLK_MAX_REQ_DATA) max_chunk_by_desc = VBLK_MAX_REQ_DATA;
        if (max_chunk_by_desc < VBLK_MAX_DESC_DATA) {
            printf("错误：队列深度过小无法进行IO (depth=%u)\n", d->depth);
            if (wf_total) fclose(wf_total);
            return;
        }
        if (chunk > max_chunk_by_desc) chunk = max_chunk_by_desc;
    uint32_t req_id = g_global_req_id++;
        
        // 自适应节流检查
        if (d->pending_requests >= d->client_limit) {
            printf("等待队列空闲... (挂起请求: %u, 限制: %u)\n", d->pending_requests, d->client_limit);
            while (d->pending_requests >= d->client_limit) {
                poll_dev(d);
                usleep(1000);
            }
        }
        
    uint16_t need_desc = 1 + ((chunk + VBLK_MAX_DESC_DATA - 1) / VBLK_MAX_DESC_DATA) + 1; // head + data parts + resp
        uint16_t idxs[need_desc];
        
        for (int i = 0; i < need_desc; i++) {
            idxs[i] = alloc_desc(d);
            if (idxs[i] == UINT16_MAX) {
                printf("错误：描述符不足\n");
                return;
            }
        }
        
        uint16_t head = idxs[0];
        uint16_t resp = idxs[need_desc - 1];
        
        // 设置请求头
        struct vblk_req_header *req_h = (struct vblk_req_header*)((char*)d->data_base + head * 4096);
        req_h->type = is_write ? 1 : 0;
        req_h->offset = offset;
        req_h->length = chunk;
        req_h->req_id = req_id;
        
        d->desc[head].addr = head * 4096;
        d->desc[head].len = sizeof(*req_h);
        d->desc[head].flags = VRING_DESC_F_NEXT;
        d->desc[head].next = idxs[1];
        
        // 数据描述符
        if (is_write) {
            // 写时从源文件 (base + processed) 位置读取
            if (fseek(wf_total, (long)processed, SEEK_SET) != 0) {
                perror("fseek");
                fclose(wf_total);
                return;
            }
        }
        
        size_t left = chunk;
        int data_desc = need_desc - 2;
        for (int di = 0; di < data_desc; di++) {
            uint16_t didx = idxs[1 + di];
            struct vring_desc *dc = &d->desc[didx];
            size_t piece = left > VBLK_MAX_DESC_DATA ? VBLK_MAX_DESC_DATA : left;
            dc->addr = didx * 4096;
            dc->len = piece;
            dc->flags = 0; // read 数据缓冲不加 WRITE 标记
            dc->next = 0;
            if (is_write) {
                size_t r = fread((char*)d->data_base + dc->addr, 1, piece, wf_total);
                if (r < piece) memset((char*)d->data_base + dc->addr + r, 0, piece - r);
            }
            
            left -= piece;
            dc->flags |= VRING_DESC_F_NEXT;
            dc->next = (di + 1 == data_desc) ? resp : idxs[1 + di + 1];
        }
        
    processed += chunk; // 累积已处理字节以便下一次分片定位源文件
        
        // 响应描述符
        struct vblk_resp_header *resp_h = (struct vblk_resp_header*)((char*)d->data_base + resp * 4096);
        memset(resp_h, 0, sizeof(*resp_h));
        d->desc[resp].addr = resp * 4096;
        d->desc[resp].len = sizeof(*resp_h);
        d->desc[resp].flags = VRING_DESC_F_WRITE;
        d->desc[resp].next = 0;
        
    // 提交到avail环
    uint16_t pre_avail = d->avail->idx;
    uint16_t pre_used = d->used->idx;
    uint16_t slot = d->avail->idx % d->depth;
    d->avail->ring[slot] = head;
    __sync_synchronize();
    d->avail->idx++;
        
        // 增加pending计数
        d->pending_requests++;
        
        struct task_entry *te = add_task(req_id);
        if (te) {
            te->req_id = req_id;
            te->is_write = is_write;
            te->is_async = async;
            te->submit_ms = now_ms();
            te->offset = offset;
            te->length = chunk;
            strncpy(te->file, file, sizeof(te->file) - 1);
            te->dev = d;
            te->head_desc = head;
            te->resp_desc = resp;
        }
        if (async && g_log_async) {
            int data_desc = (int)need_desc - 2;
         printf("[异步提交] 设备=%s id=%u 类型=%s 偏移=%" PRIu64 " 长度=%zu 片段=%d head=%u resp=%u avail=%u->%u used=%u 待处理=%u/%u\n",
             d->name, req_id, is_write?"写":"读", (uint64_t)offset, chunk, data_desc, head, resp,
                   pre_avail, d->avail->idx, pre_used, d->pending_requests, d->client_limit);
        }
        
    remaining -= chunk;
    offset += chunk; // 设备逻辑偏移向前推进
        
        if (!async) {
            uint64_t wait_start = now_ms();
            while (d->last_used == d->used->idx) {
                poll_dev(d);
                usleep(2000); // 2ms
                if (now_ms() - wait_start > 5000) {
                    printf("[超时诊断] 同步IO等待超过5s: req_id=%u head=%u avail_idx=%u used_idx=%u last_used=%u pending=%u depth=%u\n",
                           req_id, head, d->avail->idx, d->used->idx, d->last_used, d->pending_requests, d->depth);
                    // 打印部分描述符链
                    struct vring_desc *hd = &d->desc[head];
                    printf("[链] head(len=%u flags=%u next=%u) -> ", hd->len, hd->flags, hd->next);
                    uint16_t curp = hd->next; int hops=0;
                    while (curp < d->depth && hops < 10) {
                        struct vring_desc *cd = &d->desc[curp];
                        printf("%u(len=%u f=%u n=%u)%s", curp, cd->len, cd->flags, cd->next, (cd->flags & VRING_DESC_F_WRITE)?"[RESP]":" -> ");
                        if (cd->flags & VRING_DESC_F_WRITE) break;
                        curp = cd->next; hops++;
                    }
                    printf("\n");
                    break; // 避免无限阻塞
                }
            }
            poll_dev(d);
        } else if (g_log_async) {
            printf("[异步返回] 已提交请求，当前待处理=%u 限制=%u (可继续提交/执行其他命令)\n", d->pending_requests, d->client_limit);
        }
        
    if (async && remaining) poll_all();
    }
    if (wf_total) fclose(wf_total);
}

/* 包装写操作: 校验对齐 -> submit_rw */
static void cmd_write(const char *file, uint64_t off, int async) {
    if (!g_cur) {
        printf("错误：请先使用 'use' 命令选择设备\n");
        return;
    }
    
    FILE *f = fopen(file, "rb");
    if (!f) {
        perror("打开文件失败");
        return;
    }
    fseek(f, 0, SEEK_END);
    size_t sz = ftell(f);
    fclose(f);
    
    if (sz % 512 || off % 512) {
        puts("错误：偏移量和文件大小必须512字节对齐");
        return;
    }
    
    submit_rw(g_cur, 1, file, off, sz, async);
}

/* 包装读操作: 校验对齐 -> submit_rw */
static void cmd_read(const char *file, uint64_t off, size_t len, int async) {
    if (!g_cur) {
        printf("错误：请先使用 'use' 命令选择设备\n");
        return;
    }
    
    if (len % 512 || off % 512) {
        puts("错误：偏移量和长度必须512字节对齐");
        return;
    }
    
    submit_rw(g_cur, 0, file, off, len, async);
}

/* 列出本地尚未完成任务 */
static void cmd_status() {
    poll_all();
    int pending = 0;
    for (int i = 0; i < task_count; i++) {
        if (!tasks[i].done) {
            if (pending == 0) printf("本地待完成请求:\n");
         printf("  id=%u 设备=%s 类型=%s(%s) 长度=%u 文件=%s\n",
                   tasks[i].req_id,
                   tasks[i].dev ? tasks[i].dev->name : "?",
             tasks[i].is_write ? "写入" : "读取",
             tasks[i].is_async ? "异步" : "同步",
                   tasks[i].length,
                   tasks[i].file);
            pending++;
        }
    }
    if (pending == 0) {
        printf("无待完成请求\n");
    }
}

/* 查询服务器全局状态 */
static void cmd_sstatus() {
    char cmd[] = "{\"cmd\":\"status\"}\n";
    
    char response[1024];
    if (send_command(cmd, response, sizeof(response)) < 0) {
        printf("查询服务端状态失败: 连接错误\n");
        return;
    }
    
    printf("[服务端状态] %s", response);
}

/* 输出帮助信息 */
static void cmd_help() {
    printf("\n=== vblk 虚拟块设备系统 - 长连接CLI帮助 ===\n\n");
    printf("设备管理命令:\n");
    printf("  create <名称> <大小> <队列深度>  - 创建新的虚拟块设备\n");
    printf("    示例: create mydev 268435456 16\n");
    printf("  start <名称>                     - 启动指定设备\n");
    printf("  reconnect <名称>                 - 重连设备（使用已保存的令牌）\n");
    printf("  delete <名称>                    - 删除设备（注意：会删除所有数据）\n");
    printf("  use <名称>                       - 切换到指定设备进行IO操作\n");
    printf("  devices                          - 列出所有设备及状态\n\n");
    printf("IO操作命令（需要先用 use 选择设备）:\n");
    printf("  write <文件> <偏移> [async]       - 写入文件数据到设备\n");
    printf("    示例: write data.bin 0\n");
    printf("    示例: write data.bin 4096 async\n");
    printf("  read <输出文件> <偏移> <长度> [async] - 从设备读取数据\n");
    printf("    示例: read output.bin 0 65536\n");
    printf("    示例: read output.bin 4096 8192 async\n\n");
    printf("状态查询:\n");
    printf("  status                           - 显示本地未完成的请求\n");
    printf("  sstatus                          - 显示服务端全局状态\n\n");
    printf("连接管理:\n");
    printf("  reconnect                        - 重新连接到服务器\n");
    printf("  disconnect                       - 断开当前连接\n");
    printf("  quit                             - 退出CLI\n\n");
    printf("重要说明:\n");
    printf("  • 所有偏移量和长度必须512字节对齐\n");
    printf("  • 设备大小必须≥256MB且512字节对齐\n");
    printf("  • 单次IO请求最大64KB，更大的请求会自动拆分\n");
    printf("  • 支持同步和异步IO模式\n");
    printf("  • 设备令牌会自动保存，支持断线重连\n");
    printf("  • 长连接会一直保持直到手动断开或程序退出\n");
    printf("  • 如果连接断开，会自动尝试重连\n\n");
}

int main() {
    printf("=== vblk 虚拟块设备系统 - 长连接CLI ===\n");
    printf("长连接模式：一次连接，多次命令。输入 'help' 查看帮助，'quit' 退出。\n\n");
    const char *elog = getenv("VBLK_ASYNC_LOG");
    if (elog && strcmp(elog, "0") == 0) g_log_async = 0;
    
    char line[256];
    while (1) {
        // 轮询所有就绪设备（只有在有设备且设备已就绪时）
        if (g_cur && g_cur->ready && task_count > 0) {
            poll_all();
        }
        
        printf("vblk-persist> ");
        fflush(stdout);
        
        if (!fgets(line, sizeof(line), stdin)) break;
        
        // 去除换行符
        char *nl = strchr(line, '\n');
        if (nl) *nl = 0;
        
        if (strlen(line) == 0) continue;
        
        char *cmd = strtok(line, " ");
        if (!cmd) continue;
        
        if (strcmp(cmd, "help") == 0) {
            cmd_help();
        } else if (strcmp(cmd, "create") == 0) {
            char *name = strtok(NULL, " ");
            char *size_str = strtok(NULL, " ");
            char *depth_str = strtok(NULL, " ");
            if (!name || !size_str || !depth_str) {
                printf("用法: create <名称> <大小> <队列深度>\n");
                continue;
            }
            size_t size = strtoull(size_str, NULL, 10);
            unsigned depth = (unsigned)strtoul(depth_str, NULL, 10);
            cmd_create(name, size, depth);
        } else if (strcmp(cmd, "start") == 0) {
            char *name = strtok(NULL, " ");
            if (!name) {
                printf("用法: start <名称>\n");
                continue;
            }
            cmd_start(name);
        } else if (strcmp(cmd, "reconnect") == 0) {
            char *name = strtok(NULL, " ");
            if (name) {
                cmd_reconnect(name);
            } else {
                // 重连服务器
                disconnect_persistent();
                if (connect_persistent() >= 0) {
                    printf("重新连接成功\n");
                } else {
                    printf("重新连接失败\n");
                }
            }
        } else if (strcmp(cmd, "delete") == 0) {
            char *name = strtok(NULL, " ");
            if (!name) {
                printf("用法: delete <名称>\n");
                continue;
            }
            cmd_delete(name);
        } else if (strcmp(cmd, "use") == 0) {
            char *name = strtok(NULL, " ");
            if (!name) {
                printf("用法: use <名称>\n");
                continue;
            }
            cmd_use(name);
        } else if (strcmp(cmd, "devices") == 0) {
            cmd_devices();
        } else if (strcmp(cmd, "write") == 0) {
            char *file = strtok(NULL, " ");
            char *off_str = strtok(NULL, " ");
            char *mode = strtok(NULL, " ");
            if (!file || !off_str) {
                printf("用法: write <文件> <偏移> [async]\n");
                continue;
            }
            uint64_t off = strtoull(off_str, NULL, 10);
            int async = (mode && strcmp(mode, "async") == 0);
            cmd_write(file, off, async);
        } else if (strcmp(cmd, "read") == 0) {
            char *file = strtok(NULL, " ");
            char *off_str = strtok(NULL, " ");
            char *len_str = strtok(NULL, " ");
            char *mode = strtok(NULL, " ");
            if (!file || !off_str || !len_str) {
                printf("用法: read <输出文件> <偏移> <长度> [async]\n");
                continue;
            }
            uint64_t off = strtoull(off_str, NULL, 10);
            size_t len = strtoull(len_str, NULL, 10);
            int async = (mode && strcmp(mode, "async") == 0);
            cmd_read(file, off, len, async);
        } else if (strcmp(cmd, "status") == 0) {
            cmd_status();
        } else if (strcmp(cmd, "sstatus") == 0) {
            cmd_sstatus();
        } else if (strcmp(cmd, "disconnect") == 0) {
            disconnect_persistent();
        } else if (strcmp(cmd, "quit") == 0) {
            break;
        } else {
            printf("未知命令: %s\n", cmd);
            printf("输入 'help' 查看帮助信息\n");
        }
    }
    
    // 清理资源
    for (int i = 0; i < g_dev_count; i++) {
        if (g_devs[i].vq_base) munmap(g_devs[i].vq_base, g_devs[i].vq_size);
        if (g_devs[i].data_base) munmap(g_devs[i].data_base, g_devs[i].data_size);
        if (g_devs[i].fd_vq > 0) close(g_devs[i].fd_vq);
        if (g_devs[i].fd_data > 0) close(g_devs[i].fd_data);
        if (g_devs[i].desc_in_use) free(g_devs[i].desc_in_use);
    }
    
    disconnect_persistent();
    return 0;
}
