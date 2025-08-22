/*
 * server_main.c
 * ---------------------------------
 * 监听 Unix 域套接字 /tmp/vblk.sock，解析简单 JSON 管理命令：
 *   create / start / delete / status / reconnect
 * 直接在同一进程上下文中处理客户端请求 (单线程串行)。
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
#include "../common/protocol.h"
#include "../common/util.h"
#include "device.h"
#include <pthread.h>

#define SOCK_PATH "/tmp/vblk.sock"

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
        exit(1);
    }
    if (listen(fd, 16) < 0) {
        perror("listen");
        exit(1);
    }
    return fd;
}

// 设备结构定义在 device.h 中

/*
 * handle_client:
 *   读取一批命令 (使用极简 strstr+sscanf 解析，不健壮但足够 PoC)
 *   根据命令调用 device 层操作，并返回 JSON 响应 (必要时附加共享内存 FDs)
 */
static void handle_client(int cfd) {
    char buf[1024];
    while (1) {
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        if (n <= 0)
            break;
        buf[n] = 0;
        if (strstr(buf, CMD_CREATE)) {
            // 取 name/size/depth (简单正则式解析, 不健壮)
            char name[64] = {0};
            size_t size = 0;
            unsigned depth = 0;
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            if ((p = strstr(buf, "\"size\"")))
                sscanf(p, "\"size\"%*[^0-9]%zu", &size);
            if ((p = strstr(buf, "\"queue_depth\"")))
                sscanf(p, "\"queue_depth\"%*[^0-9]%u", &depth);
            char err[128] = {0};
            struct vblk_device *d = vblk_create(name, size, depth, err, sizeof(err));
            fprintf(stderr, "[创建设备] 名称=%s 大小=%zu 深度=%u 结果=%p 错误=%s\n", name, size,
                    depth, (void *)d, err);
            fflush(stderr);
            if (!d) {
                dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
            } else {
                vblk_debug_dump();
                int fds[2] = {d->mem.fd_vq, d->mem.fd_data};
                char resp[512];
                snprintf(resp, sizeof(resp),
                         "{\"ok\":true,\"msg\":\"created\",\"vq_size\":%zu,\"data_size\":%zu,\"depth\":%u,\"token\":\"%s\"}\n",
                         d->mem.vq_size, d->mem.data_size, d->depth, d->token);
                vblk_send_fds(cfd, fds, 2, resp);
            }
        } else if (strstr(buf, CMD_START)) {
            char name[64] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            struct vblk_device *d = vblk_find(name);
            char err[128] = {0};
            fprintf(stderr, "[启动设备] 查找名称=%s 设备=%p\n", name, (void *)d);
            fflush(stderr);
            vblk_debug_dump();
            if (!d) {
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备未找到\"}\n");
            } else if (vblk_start(d, err, sizeof(err)) < 0) {
                dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
            } else
                dprintf(cfd, "{\"ok\":true,\"msg\":\"started\"}\n");
        } else if (strstr(buf, CMD_DELETE)) {
            char name[64] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            char err[128] = {0};
            int r = vblk_delete(name, err, sizeof(err));
            fprintf(stderr, "[删除设备] 名称=%s 结果=%d\n", name, r);
            fflush(stderr);
            if (r == 0)
                dprintf(cfd, "{\"ok\":true,\"msg\":\"deleted\"}\n");
            else if (r == VBLK_BUSY)
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备忙碌中\"}\n");
            else
                dprintf(cfd, "{\"ok\":false,\"err\":\"%s\"}\n", err);
        } else if (strstr(buf, CMD_STATUS)) {
            fprintf(stderr, "[状态查询] 客户端请求服务端状态\n");
            fflush(stderr);
            char out[1024];
            vblk_build_status(out, sizeof(out));
            write(cfd, out, strlen(out));
            write(cfd, "\n", 1);
        } else if (strstr(buf, CMD_RECONN)) {
            char name[64] = {0};
            char token[80] = {0};
            char *p;
            if ((p = strstr(buf, "\"name\"")))
                sscanf(p, "\"name\"%*[^\"]\"%63[^\"]", name);
            if ((p = strstr(buf, "\"token\"")))
                sscanf(p, "\"token\"%*[^\"]\"%63[^\"]", token);
            struct vblk_device *d = vblk_find(name);
            fprintf(stderr, "[重连请求] 设备=%s 令牌=%s 查找结果=%p\n", name,
                    token[0] ? token : "无", (void *)d);
            fflush(stderr);
            if (!d) {
                dprintf(cfd, "{\"ok\":false,\"err\":\"设备未找到\"}\n");
            } else if (token[0] == 0 || strcmp(token, d->token) != 0) {
                dprintf(cfd, "{\"ok\":false,\"err\":\"令牌无效\"}\n");
            } else {
                int fds[2] = {d->mem.fd_vq, d->mem.fd_data};
                char resp[512];
                snprintf(resp, sizeof(resp),
                         "{\"ok\":true,\"msg\":\"reconnect\",\"vq_size\":%zu,\"data_size\":%zu,\"depth\":%u,\"token\":\"%s\"}\n",
                         d->mem.vq_size, d->mem.data_size, d->depth, d->token);
                vblk_send_fds(cfd, fds, 2, resp);
            }
        } else {
            fprintf(stderr, "[未知命令] 收到未识别的命令: %s\n", buf);
            fflush(stderr);
            dprintf(cfd, "{\"ok\":false,\"err\":\"未知命令\"}\n");
        }
    }
    close(cfd);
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
        handle_client(cfd); // 同进程处理，保持设备表共享
        fprintf(stderr, "[连接断开] 客户端已断开\n");
        fflush(stderr);
    }
    close(lfd);
    return 0;
}
