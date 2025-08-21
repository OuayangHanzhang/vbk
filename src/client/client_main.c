/*
 * client_main.c
 * ---------------------------------
 * 低层测试入口：接受原始 JSON 命令参数并发送至服务器，支持接收附带 FDs。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <errno.h>
#include "../common/protocol.h"

#define SOCK_PATH "/tmp/vblk.sock"

static int connect_server(){
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if(fd<0){ perror("socket"); exit(1);} 
    struct sockaddr_un addr; memset(&addr,0,sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, SOCK_PATH, sizeof(addr.sun_path)-1);
    if(connect(fd,(struct sockaddr*)&addr,sizeof(addr))<0){ perror("connect"); exit(1);} 
    return fd;
}

static int recv_with_fds(int fd, char *out, size_t outlen){
    struct msghdr msg={0};
    struct iovec iov; iov.iov_base=out; iov.iov_len=outlen-1; msg.msg_iov=&iov; msg.msg_iovlen=1;
    char cbuf[CMSG_SPACE(sizeof(int)*4)]; msg.msg_control=cbuf; msg.msg_controllen=sizeof(cbuf);
    int fds[4]; int nfds=0;
    ssize_t n = recvmsg(fd,&msg,0);
    if(n<=0) return -1; out[n]=0;
    for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg); c; c=CMSG_NXTHDR(&msg,c)){
        if(c->cmsg_level==SOL_SOCKET && c->cmsg_type==SCM_RIGHTS){
            nfds = (c->cmsg_len - CMSG_LEN(0))/sizeof(int);
            memcpy(fds, CMSG_DATA(c), sizeof(int)*nfds);
        }
    }
    if(nfds){
        printf("received %d fds:\n", nfds);
        for(int i=0;i<nfds;i++) printf(" fd[%d]=%d\n", i, fds[i]);
    }
    return 0;
}

static void send_line(int fd, const char *line){
    write(fd, line, strlen(line));
    char buf[512];
    if(recv_with_fds(fd, buf, sizeof(buf))==0){ printf("resp: %s", buf);} else puts("no resp");
}

int main(int argc, char **argv){
    if(argc<2){
        fprintf(stderr,"usage: %s <cmd raw json string>\n", argv[0]);
        return 1;
    }
    int fd = connect_server();
    send_line(fd, argv[1]);
    close(fd);
    return 0;
}
