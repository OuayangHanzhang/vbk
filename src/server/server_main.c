/*
 * server_main.c
 * ---------------------------------
 * 监听 Unix 域套接字 /tmp/vblk.sock，解析简单 JSON 管理命令：
 *   create / start / delete / status / reconnect
 * 每个客户端连接由独立线程处理；设备表操作由全局互斥量保护。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <stdint.h>
#include <stdbool.h>
#include <pthread.h>

#include "../common/protocol.h"
#include "../common/util.h"
#include "device.h"

#define SOCK_PATH "/tmp/vblk.sock"

/* 全局设备操作互斥，避免多客户端并发修改设备表造成竞态 */
static pthread_mutex_t g_dev_mutex = PTHREAD_MUTEX_INITIALIZER;

/* 创建并监听 Unix 域套接字 */
static int setup_listener() {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        exit(1);
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path) - 1);
    unlink(SOCK_PATH);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("bind");
        close(fd);
        exit(1);
    }
    if (listen(fd, 16) < 0) {
        perror("listen");
        close(fd);
        exit(1);
    }
    return fd;
}

/* 处理单个客户端连接：解析命令并调用 device 层 */
static void handle_client(int cfd) {
    char buf[2048];
    while (1) {
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        if (n <= 0)
            break;
        buf[n] = '\0';

        if (strstr(buf, CMD_CREATE)) {
            // 解析 name/size/depth
            char name[64] = {0};
            size_t size = 0;
            unsigned depth = 0;
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            if ((p = strstr(buf, "\"size\"")))
                sscanf(p, "\"size\"%*[^0-9]%zu", &size);
            if ((p = strstr(buf, "\"depth\"")))
                sscanf(p, "\"depth\"%*[^0-9]%u", &depth);
            if (depth == 0) {
                // 兼容客户端使用的 queue_depth 字段名
                if ((p = strstr(buf, "\"queue_depth\"")))
                    sscanf(p, "\"queue_depth\"%*[^0-9]%u", &depth);
            }

            char err[128] = {0};
            pthread_mutex_lock(&g_dev_mutex);
            struct vblk_device *d = vblk_create(name, size, depth, err, sizeof(err));
            if (!d) {
                pthread_mutex_unlock(&g_dev_mutex);
                dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
            } else {
                vblk_debug_dump();
                int fds[2] = {d->mem.fd_vq, d->mem.fd_data};
                char resp[512];
                snprintf(resp, sizeof(resp),
                         "{\"ok\":true,\"msg\":\"created\",\"vq_size\":%zu,\"data_size\":%zu,\"depth\":%u,\"token\":\"%s\"}\n",
                         d->mem.vq_size, d->mem.data_size, d->depth, d->token);
                vblk_send_fds(cfd, fds, 2, resp);
                pthread_mutex_unlock(&g_dev_mutex);
            }
        } else if (strstr(buf, CMD_START)) {
            char name[64] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            char err[128] = {0};
            pthread_mutex_lock(&g_dev_mutex);
            struct vblk_device *d = vblk_find(name);
            fprintf(stderr, "[启动设备] 查找名称=%s 设备=%p\n", name, (void *)d);
            vblk_debug_dump();
            int rc = 0;
            if (!d) {
                pthread_mutex_unlock(&g_dev_mutex);
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备未找到\"}\n");
            } else {
                rc = vblk_start(d, err, sizeof(err));
                pthread_mutex_unlock(&g_dev_mutex);
                if (rc < 0)
                    dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
                else
                    dprintf(cfd, "{\"ok\":true,\"msg\":\"started\"}\n");
            }
        } else if (strstr(buf, CMD_DELETE)) {
            char name[64] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            char err[128] = {0};
            pthread_mutex_lock(&g_dev_mutex);
            int r = vblk_delete(name, err, sizeof(err));
            pthread_mutex_unlock(&g_dev_mutex);
            if (r == 0)
                dprintf(cfd, "{\"ok\":true,\"msg\":\"deleted\"}\n");
            else if (r == VBLK_BUSY)
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备忙碌中\"}\n");
            else
                dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
        } else if (strstr(buf, CMD_STATUS)) {
            char out[1024] = {0};
            pthread_mutex_lock(&g_dev_mutex);
            vblk_build_status(out, sizeof(out));
            pthread_mutex_unlock(&g_dev_mutex);
            ssize_t wn = write(cfd, out, strlen(out));
            if (wn < 0) perror("write");
            ssize_t wn2 = write(cfd, "\n", 1);
            if (wn2 < 0) perror("write");
        } else if (strstr(buf, CMD_RECONN)) {
            char name[64] = {0};
            char token[80] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            if ((p = strstr(buf, "\"token\"")))
                sscanf(p, "\"token\"%*[^\"]\"%63[^\"]", token);
            pthread_mutex_lock(&g_dev_mutex);
            struct vblk_device *d = vblk_find(name);
            fprintf(stderr, "[重连请求] 设备=%s 令牌=%s 查找结果=%p\n", name,
                    token[0] ? token : "无", (void *)d);
            fflush(stderr);
            if (!d) {
                pthread_mutex_unlock(&g_dev_mutex);
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备未找到\"}\n");
            } else if (token[0] == 0 || strcmp(token, d->token) != 0) {
                pthread_mutex_unlock(&g_dev_mutex);
                dprintf(cfd, "{\"ok\":false,\"err\":\"令牌无效\"}\n");
            } else {
                int fds[2] = {d->mem.fd_vq, d->mem.fd_data};
                char resp[512];
                snprintf(resp, sizeof(resp),
                         "{\"ok\":true,\"msg\":\"reconnect\",\"vq_size\":%zu,\"data_size\":%zu,\"depth\":%u,\"token\":\"%s\"}\n",
                         d->mem.vq_size, d->mem.data_size, d->depth, d->token);
                vblk_send_fds(cfd, fds, 2, resp);
                pthread_mutex_unlock(&g_dev_mutex);
            }
        } else {
            fprintf(stderr, "[未知命令] 收到未识别的命令: %s\n", buf);
            fflush(stderr);
            dprintf(cfd, "{\"ok\":false,\"err\":\"未知命令\"}\n");
        }
    }
    close(cfd);
}

/* 每连接线程入口 */
static void *client_thread(void *arg) {
    int cfd = *(int *)arg;
    free(arg);
    handle_client(cfd);
    fprintf(stderr, "[连接断开] 客户端已断开\n");
    fflush(stderr);
    return NULL;
}

int main() {
    int lfd = setup_listener();
    printf("=== vblk 虚拟块设备服务器已启动 ===\n");
    printf("监听地址: %s\n", SOCK_PATH);
    printf("等待客户端连接...\n");
    while (1) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR)
                continue;
            perror("accept");
            break;
        }
        fprintf(stderr, "[新连接] 客户端已连接\n");
        fflush(stderr);
        // 为每个客户端创建独立线程处理
        pthread_t tid;
        int *pcfd = (int *)malloc(sizeof(int));
        if (!pcfd) {
            close(cfd);
            continue;
        }
        *pcfd = cfd;
        if (pthread_create(&tid, NULL, client_thread, pcfd) == 0) {
            pthread_detach(tid);
        } else {
            perror("pthread_create");
            close(cfd);
            free(pcfd);
        }
    }
    close(lfd);
    return 0;
}
