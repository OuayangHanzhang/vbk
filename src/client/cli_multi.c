/*
 * vblk 多设备交互 CLI
 * ---------------------------------
 * 主要职责：
 * 1. 与服务器 (Unix 域套接字 /tmp/vblk.sock) 交互：create / start / reconnect / delete / status
 * 2. 维护多个设备的会话 (session_dev) ：保存 vring / data 映射、令牌、队列使用状态
 * 3. 组装并提交块设备请求 (READ / WRITE)，支持自动拆分与异步
 * 4. 自适应节流：根据近期“队列满”次数调整客户端并发上限，避免过度排队
 * 5. 重连恢复：重新 mmap ring，复位本地描述符占用，并同步已完成进度
 *
 * 关键数据流：
 *   submit_rw -> 申请若干描述符 -> 构造 head(desc0) + data descs + resp(descN)
 *             -> 推入 avail ring -> 服务器完成后放入 used ring -> poll_dev 回收
 *
 * 关键注意：
 *   - 读写偏移 / 长度需 512B 对齐
 *   - 单个请求数据长度 <= VBLK_MAX_REQ_DATA，内部再按 VBLK_MAX_DESC_DATA 分片
 *   - 自适应节流范围：初始 depth/4，上限约 depth/2，下限 1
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
    char name[64];              // 设备名
    int fd_vq;                  // vring 区域的 FD (mmap)
    int fd_data;                // data 区域的 FD (mmap)
    void *vq_base;              // vring 映射基址 (包含 header + desc/avail/used)
    void *data_base;            // 数据页映射基址
    size_t vq_size;             // vring 区域大小
    size_t data_size;           // data 区域大小
    unsigned depth;             // 队列深度 (desc 数量)
    int ready;                  // 是否已 start
    struct vblk_vring_header *hdr; // header 指针 (包含偏移 / magic / depth)
    struct vring_desc *desc;    // 描述符数组
    struct vring_avail *avail;  // avail ring
    struct vring_used *used;    // used ring
    uint16_t last_used;         // 客户端已消费的 used->idx 快照
    uint8_t *desc_in_use;       // 位图：1=已分配，只在客户端生命周期内有效
    uint16_t alloc_cursor;      // 环形扫描起点 (减少碎片)
    uint32_t req_id_base;       // 递增请求 ID 基数
    char token[64];             // 重连 token

    /* 自适应节流相关：仅客户端本地逻辑，不与服务器通信 */
    uint32_t client_limit;      // 当前允许未完成请求最大值
    uint32_t pending_requests;  // 当前未完成请求计数
    uint64_t last_check_ms;     // 上次调节窗口起始时间
    uint32_t recent_busy_count; // 最近窗口内因 desc 不足而被迫等待的次数
};

static struct session_dev g_devs[16]; static int g_dev_count=0; static struct session_dev *g_cur=NULL;
struct task_entry { uint32_t req_id; int is_write; uint64_t submit_ms; uint64_t offset; uint32_t length; char file[128]; uint16_t head_desc; uint16_t resp_desc; int done; struct session_dev *dev; };
static struct task_entry tasks[1024]; static int task_count=0;

static int connect_server(){ int fd=socket(AF_UNIX,SOCK_STREAM,0); if(fd<0){perror("socket"); return -1;} struct sockaddr_un a; memset(&a,0,sizeof(a)); a.sun_family=AF_UNIX; strncpy(a.sun_path,SOCK_PATH,sizeof(a.sun_path)-1); if(connect(fd,(struct sockaddr*)&a,sizeof(a))<0){ perror("connect"); close(fd); return -1;} return fd; }

static int recv_fds_json(int sock, int *fds, int maxfds, char *json, size_t jsonsz){ struct msghdr msg={0}; struct iovec iov; iov.iov_base=json; iov.iov_len=jsonsz-1; msg.msg_iov=&iov; msg.msg_iovlen=1; char cbuf[CMSG_SPACE(sizeof(int)*8)]; msg.msg_control=cbuf; msg.msg_controllen=sizeof(cbuf); ssize_t n=recvmsg(sock,&msg,0); if(n<=0) return -1; json[n]=0; int nf=0; for(struct cmsghdr *c=CMSG_FIRSTHDR(&msg); c; c=CMSG_NXTHDR(&msg,c)){ if(c->cmsg_level==SOL_SOCKET && c->cmsg_type==SCM_RIGHTS){ nf=(c->cmsg_len-CMSG_LEN(0))/sizeof(int); if(nf>maxfds) nf=maxfds; memcpy(fds,CMSG_DATA(c),sizeof(int)*nf);} } return nf; }

static struct session_dev* find_dev(const char *name){ for(int i=0;i<g_dev_count;i++) if(strcmp(g_devs[i].name,name)==0) return &g_devs[i]; return NULL; }
static struct session_dev* add_dev(struct session_dev *tmp){ if(g_dev_count>=16) return NULL; g_devs[g_dev_count]=*tmp; return &g_devs[g_dev_count++]; }
static void remove_dev_idx(int idx){
    if(idx<0||idx>=g_dev_count) return;
    struct session_dev *d=&g_devs[idx];
    if(d->vq_base) munmap(d->vq_base,d->vq_size);
    if(d->data_base) munmap(d->data_base,d->data_size);
    if(d->fd_vq>0) close(d->fd_vq);
    if(d->fd_data>0) close(d->fd_data);
    for(int j=idx+1;j<g_dev_count;j++) g_devs[j-1]=g_devs[j];
    g_dev_count--;
    if(g_cur && (g_cur==d)) g_cur = (g_dev_count>0)? &g_devs[0]: NULL;
}
static void remove_dev_name(const char *name){ for(int i=0;i<g_dev_count;i++) if(strcmp(g_devs[i].name,name)==0){ remove_dev_idx(i); break; } }

/*
 * map_sections:
 *   基于 header 中的偏移建立本地指针，并初始化本地管理结构：
 *   - desc_in_use 位图重新分配 (重连/切换时清零)
 *   - last_used 从 0 开始（重连后会再同步 used->idx）
 *   - 初始化自适应节流窗口 (client_limit 初始为 depth/4)
 */
static void map_sections(struct session_dev *d){
    if(!d->vq_base) return;
    d->hdr=(struct vblk_vring_header*)d->vq_base;
    if(d->hdr->magic!=VBLK_VRING_MAGIC){ fprintf(stderr,"bad magic\n"); return; }
    d->depth=d->hdr->depth;
    d->desc=(struct vring_desc*)((char*)d->vq_base+d->hdr->desc_off);
    d->avail=(struct vring_avail*)((char*)d->vq_base+d->hdr->avail_off);
    d->used =(struct vring_used *)((char*)d->vq_base+d->hdr->used_off);
    d->last_used=0;
    if(d->desc_in_use) free(d->desc_in_use);
    d->desc_in_use=calloc(d->depth,1);
    d->alloc_cursor=0;
    d->client_limit = d->depth / 4;
    d->pending_requests = 0;
    d->last_check_ms = now_ms();
    d->recent_busy_count = 0;
}

static void cmd_create(const char *name,size_t size,unsigned depth){
    int sock=connect_server(); if(sock<0) return;
    char line[256]; snprintf(line,sizeof(line),"{\"cmd\":\"create\",\"name\":\"%s\",\"size\":%zu,\"queue_depth\":%u}\n",name,size,depth);
    if(write(sock,line,strlen(line))<0){ perror("write"); close(sock); return; }
    int fds[4]; char json[512]; int nf=recv_fds_json(sock,fds,4,json,sizeof(json)); printf("server: %s", json);
    if(strstr(json,"\"ok\":true") && nf>=2){
        struct session_dev tmp={0}; snprintf(tmp.name,sizeof(tmp.name),"%s",name);
        tmp.fd_vq=fds[0]; tmp.fd_data=fds[1]; size_t vq_sz=0,data_sz=0; unsigned dep=depth;
        if(strstr(json,"vq_size")) sscanf(strstr(json,"vq_size"),"vq_size\"%*[^0-9]%zu", &vq_sz);
        if(strstr(json,"data_size")) sscanf(strstr(json,"data_size"),"data_size\"%*[^0-9]%zu", &data_sz);
        if(strstr(json,"depth")) sscanf(strstr(json,"depth"),"depth\"%*[^0-9]%u", &dep);
        tmp.vq_size=vq_sz; tmp.data_size=data_sz; tmp.depth=dep;
    char *ptok=strstr(json,"\"token\""); 
    if(ptok){ 
        if(sscanf(ptok,"\"token\"%*[^\"]\"%63[^\"]", tmp.token)==1){ 
            printf("saved token %s\n", tmp.token); 
            // 将 token 持久化，便于进程重启后自动重连
            char token_file[128];
            snprintf(token_file, sizeof(token_file), ".vblk_token_%s", name);
            FILE *tf = fopen(token_file, "w");
            if(tf) {
                fprintf(tf, "%s\n", tmp.token);
                fclose(tf);
            }
        } 
    }
        tmp.vq_base=mmap(NULL,vq_sz,PROT_READ|PROT_WRITE,MAP_SHARED,tmp.fd_vq,0);
        tmp.data_base=mmap(NULL,data_sz,PROT_READ|PROT_WRITE,MAP_SHARED,tmp.fd_data,0);
        map_sections(&tmp); struct session_dev *nd=add_dev(&tmp); g_cur=nd; printf("mapped %s depth=%u\n", nd->name, nd->depth);
    }
    close(sock);
}

static void cmd_start(const char *name){
    int sock=connect_server(); if(sock<0) return;
    char line[128];
    snprintf(line,sizeof(line),"{\"cmd\":\"start\",\"name\":\"%s\"}\n", name);
    if(write(sock,line,strlen(line))<0) perror("write");
    char buf[256]; int n=read(sock,buf,sizeof(buf)-1);
    if(n>0){
        buf[n]=0; printf("server: %s", buf);
        if(strstr(buf,"\"ok\":true")){
            struct session_dev *d=find_dev(name); if(d) d->ready=1;
        }
    }
    close(sock);
}
static void cmd_reconnect(const char *name){
    int sock=connect_server(); if(sock<0) return; 
    struct session_dev *od=find_dev(name);
    char line[256]; 
    
    // 若当前进程未持有 token，尝试从文件加载，用于崩溃后恢复
    if((!od || !od->token[0])) {
        char token_file[128];
        snprintf(token_file, sizeof(token_file), ".vblk_token_%s", name);
        FILE *tf = fopen(token_file, "r");
        if(tf) {
            char file_token[64] = {0};
            if(fgets(file_token, sizeof(file_token), tf)) {
                // 去掉换行符
                char *nl = strchr(file_token, '\n');
                if(nl) *nl = '\0';
                
                if(!od) {
                    // 创建新的设备条目
                    struct session_dev tmp = {0};
                    snprintf(tmp.name, sizeof(tmp.name), "%s", name);
                    strncpy(tmp.token, file_token, sizeof(tmp.token)-1);
                    od = add_dev(&tmp);
                } else {
                    strncpy(od->token, file_token, sizeof(od->token)-1);
                }
                printf("loaded token from file: %s\n", file_token);
            }
            fclose(tf);
        }
    }
    
    if(od && od->token[0]){ 
        snprintf(line,sizeof(line),"{\"cmd\":\"reconnect\",\"name\":\"%s\",\"token\":\"%s\"}\n", name,od->token); 
        printf("reconnect using token %s\n", od->token);
    } else {
        snprintf(line,sizeof(line),"{\"cmd\":\"reconnect\",\"name\":\"%s\"}\n", name);
    }
    if(write(sock,line,strlen(line))<0) perror("write");
    int fds[4]; char json[512];
    int nf=recv_fds_json(sock,fds,4,json,sizeof(json));
    printf("server: %s", json);
    if(strstr(json,"\"ok\":true") && nf>=2){
        struct session_dev *d=find_dev(name);
        size_t vq_sz=0,data_sz=0; unsigned dep=0;
        if(strstr(json,"vq_size")) sscanf(strstr(json,"vq_size"),"vq_size\"%*[^0-9]%zu", &vq_sz);
        if(strstr(json,"data_size")) sscanf(strstr(json,"data_size"),"data_size\"%*[^0-9]%zu", &data_sz);
        if(strstr(json,"depth")) sscanf(strstr(json,"depth"),"depth\"%*[^0-9]%u", &dep);
        char tok[64]={0}; char *pt=strstr(json,"\"token\""); if(pt) sscanf(pt,"\"token\"%*[^\"]\"%63[^\"]", tok);
        if(!d){
            struct session_dev tmp={0};
            snprintf(tmp.name,sizeof(tmp.name),"%s", name);
            tmp.fd_vq=fds[0]; tmp.fd_data=fds[1];
            tmp.vq_size=vq_sz; tmp.data_size=data_sz; tmp.depth=dep;
            tmp.vq_base=mmap(NULL,vq_sz,PROT_READ|PROT_WRITE,MAP_SHARED,tmp.fd_vq,0);
            tmp.data_base=mmap(NULL,data_sz,PROT_READ|PROT_WRITE,MAP_SHARED,tmp.fd_data,0);
            map_sections(&tmp);
            if(tok[0]) strncpy(tmp.token,tok,sizeof(tmp.token)-1);
            
            // 初始化自适应节流字段 (重连作为新会话起点)
            tmp.client_limit = tmp.depth / 4;
            tmp.pending_requests = 0;
            tmp.last_check_ms = now_ms();
            tmp.recent_busy_count = 0;
            
            d=add_dev(&tmp);
        } else {
            if(d->vq_base) munmap(d->vq_base,d->vq_size);
            if(d->data_base) munmap(d->data_base,d->data_size);
            close(d->fd_vq); close(d->fd_data);
            d->fd_vq=fds[0]; d->fd_data=fds[1];
            d->vq_size=vq_sz; d->data_size=data_sz; d->depth=dep;
            d->vq_base=mmap(NULL,vq_sz,PROT_READ|PROT_WRITE,MAP_SHARED,d->fd_vq,0);
            d->data_base=mmap(NULL,data_sz,PROT_READ|PROT_WRITE,MAP_SHARED,d->fd_data,0);
            map_sections(d);
            if(tok[0]) strncpy(d->token,tok,sizeof(d->token)-1);
            
            // 重置自适应节流状态 (旧映射失效)
            d->client_limit = d->depth / 4;
            d->pending_requests = 0;
            d->last_check_ms = now_ms();
            d->recent_busy_count = 0;
        }
        if(d){ 
            d->ready=1; 
            g_cur=d;
            
            // 重连后：同步队列消费进度，防止重复消费旧 used entries
            if(d->used) {
                d->last_used = d->used->idx;
                printf("重连恢复: 队列状态已同步 (used_idx=%u)\n", d->last_used);
            }
            
            // 重连后：本地描述符使用位图失效，全部清零
            if(d->desc_in_use) {
                memset(d->desc_in_use, 0, d->depth);
                d->alloc_cursor = 0;
                printf("重连恢复: 描述符状态已重置\n");
            }
        }
    }
    close(sock);
}

static void cmd_delete(const char *name){
    int sock=connect_server(); if(sock<0) return;
    char line[160]; snprintf(line,sizeof(line),"{\"cmd\":\"delete\",\"name\":\"%s\"}\n", name);
    if(write(sock,line,strlen(line))<0) perror("write");
    char buf[256]; int n=read(sock,buf,sizeof(buf)-1);
    if(n>0){ 
        buf[n]=0; 
        printf("server: %s", buf); 
        if(strstr(buf,"\"ok\":true")) {
            remove_dev_name(name);
            
            // 清理 token 文件 (防止遗留无主设备令牌)
            char token_file[128];
            snprintf(token_file, sizeof(token_file), ".vblk_token_%s", name);
            if(unlink(token_file) == 0) {
                printf("已删除令牌文件: %s\n", token_file);
            }
        }
    }
    close(sock);
}

static void cmd_status_server(){
    int sock=connect_server(); if(sock<0) return;
    const char *line="{\"cmd\":\"status\"}\n";
    if(write(sock,line,strlen(line))<0) perror("write");
    char buf[2048]; int n=read(sock,buf,sizeof(buf)-1);
    if(n>0){ buf[n]=0; printf("server: %s\n", buf); }
    close(sock);
}

/*
 * alloc_descs:
 *   从本地位图按环形扫描方式分配 need 个未占用描述符。
 *   - 成功: 写入 idxs[]，返回 0，更新 alloc_cursor
 *   - 失败: 回滚已分配并返回 -1 (调用方可视为 busy 并稍后重试)
 */
static int alloc_descs(struct session_dev *d,int need,uint16_t *idxs){ int found=0; int scanned=0; uint16_t cur=d->alloc_cursor; while(scanned < (int)d->depth && found<need){ if(!d->desc_in_use[cur]){ d->desc_in_use[cur]=1; idxs[found++]=cur; } cur=(cur+1)%d->depth; scanned++; } if(found<need){ for(int i=0;i<found;i++) d->desc_in_use[idxs[i]]=0; return -1; } d->alloc_cursor=cur; return 0; }

static struct task_entry* add_task(uint32_t id){ if(task_count>=1024) return NULL; tasks[task_count].req_id=id; tasks[task_count].done=0; return &tasks[task_count++]; }
// static int out_tasks(){ int c=0; for(int i=0;i<task_count;i++) if(!tasks[i].done) c++; return c; }

/*
 * poll_dev:
 *   消费 used ring 中已完成的请求：
 *     1. 匹配任务表 -> 标记完成 / 更新 pending_requests
 *     2. READ: 将 data desc 内容按原始 offset 写入文件
 *     3. 释放描述符链 (位图清零)
 */
static void poll_dev(struct session_dev *d){
    if(!d->used) return;
    while(d->last_used != d->used->idx){
        uint16_t slot=d->last_used % d->depth; uint16_t head=d->used->ring[slot].id; d->last_used++;
        struct vring_desc *hd=&d->desc[head];
        struct vblk_req_header *rh=(struct vblk_req_header*)((char*)d->data_base + hd->addr);
        for(int i=0;i<task_count;i++){
            if(tasks[i].dev==d && tasks[i].req_id==rh->req_id && !tasks[i].done){
                tasks[i].done=1;
                if(d->pending_requests > 0) d->pending_requests--; // 回收并发占位
                if(!tasks[i].is_write){
                    FILE *fo=fopen(tasks[i].file,"r+b"); if(!fo) fo=fopen(tasks[i].file,"wb+");
                    if(fo){
                        fseek(fo,(long)tasks[i].offset,SEEK_SET);
                        uint16_t cur=hd->next; size_t remain=tasks[i].length;
                        while(cur<d->depth && remain){
                            struct vring_desc *dc=&d->desc[cur];
                            size_t chunk=dc->len; if(chunk>remain) chunk=remain;
                            fwrite((char*)d->data_base + dc->addr,1,chunk,fo);
                            remain-=chunk;
                            if(!(dc->flags & VRING_DESC_F_NEXT)) break;
                            cur=dc->next;
                        }
                        fclose(fo);
                    }
                }
                break;
            }
        }
        // 释放描述符链
        uint16_t cur=head; int guard=0; while(1){ if(cur>=d->depth) break; struct vring_desc *desc=&d->desc[cur]; d->desc_in_use[cur]=0; if(!(desc->flags & VRING_DESC_F_NEXT)) break; cur=desc->next; if(++guard>(int)d->depth) break; }
    }
}

static void poll_all(){ for(int i=0;i<g_dev_count;i++) poll_dev(&g_devs[i]); }

/*
 * submit_rw:
 *   高层入口：按最大可提交尺寸切片 (chunk) 生成请求链：
 *     head(desc0, 请求头) -> data desc(s) -> resp(descN, 写模式)
 *   自适应节流：
 *     - 每秒窗口评估 recent_busy_count：大于阈值降低并发，小于阈值缓慢提升
 *     - 申请 desc 失败视为 busy 事件
 *     - pending_requests >= client_limit 时主动等待 (轮询 + usleep)
 */
static void submit_rw(struct session_dev *d,int is_write,const char *file,uint64_t offset,size_t length,int async){
    if(!d||!d->ready){ puts("错误：设备未就绪，请先选择并启动设备"); return; }

    uint64_t now = now_ms();
    if(now - d->last_check_ms > 1000){
        if(d->recent_busy_count > 10){
            if(d->client_limit > 1) d->client_limit--; // 降低并发
        } else if(d->recent_busy_count < 3 && d->client_limit < d->depth/2){
            d->client_limit++; // 适度提升
        }
        d->recent_busy_count = 0;
        d->last_check_ms = now;
        printf("[节流] 设备=%s 并发限制=%u 待处理=%u\n", d->name, d->client_limit, d->pending_requests);
    }

    while(d->pending_requests >= d->client_limit){
        poll_all();
        usleep(1000);
    }

    size_t max_chunk=VBLK_MAX_DESC_DATA*(d->depth-2);
    if(max_chunk>VBLK_MAX_REQ_DATA) max_chunk=VBLK_MAX_REQ_DATA;
    size_t remaining=length;
    while(remaining){
        size_t chunk=remaining; if(chunk>max_chunk) chunk=max_chunk;
        size_t data_desc=(chunk+VBLK_MAX_DESC_DATA-1)/VBLK_MAX_DESC_DATA;
        int need=2+data_desc; // head + data_desc + resp
        uint16_t idxs[64];
        if(alloc_descs(d,need,idxs)<0){
            d->recent_busy_count++;
            poll_all();
            usleep(500);
            continue;
        }
        uint16_t head=idxs[0],resp=idxs[need-1];
        uint32_t req_id=++d->req_id_base;
        struct vblk_req_header *rh=(struct vblk_req_header*)((char*)d->data_base + head*4096);
        rh->type=is_write?VBLK_REQ_WRITE:VBLK_REQ_READ;
        rh->offset=offset;
        rh->length=chunk;
        rh->req_id=req_id;
        d->desc[head].addr=head*4096;
        d->desc[head].len=sizeof(*rh);
        d->desc[head].flags=VRING_DESC_F_NEXT;
        d->desc[head].next=idxs[1];
        FILE *wf=NULL;
        if(is_write){ wf=fopen(file,"rb"); if(!wf){ perror("打开写入文件失败"); return;} fseek(wf,(long)offset,SEEK_SET);} 
        size_t left=chunk; for(size_t di=0; di<data_desc; di++){ uint16_t didx=idxs[1+di]; struct vring_desc *dc=&d->desc[didx]; size_t piece= left>VBLK_MAX_DESC_DATA?VBLK_MAX_DESC_DATA:left; dc->addr=didx*4096; dc->len=piece; dc->flags=0; dc->next=0; if(is_write){ size_t r=fread((char*)d->data_base + dc->addr,1,piece,wf); if(r<piece) memset((char*)d->data_base + dc->addr + r,0,piece-r);} left-=piece; dc->flags|=VRING_DESC_F_NEXT; dc->next=(di+1==data_desc)? resp : idxs[1+di+1]; }
        if(wf) fclose(wf);
        struct vblk_resp_header *resp_h=(struct vblk_resp_header*)((char*)d->data_base + resp*4096); memset(resp_h,0,sizeof(*resp_h));
        d->desc[resp].addr=resp*4096; d->desc[resp].len=sizeof(*resp_h); d->desc[resp].flags=VRING_DESC_F_WRITE; d->desc[resp].next=0;
        uint16_t slot=d->avail->idx % d->depth; d->avail->ring[slot]=head; __sync_synchronize(); d->avail->idx++;
        d->pending_requests++;
        struct task_entry *te=add_task(req_id); if(te){ te->req_id=req_id; te->is_write=is_write; te->submit_ms=now_ms(); te->offset=offset; te->length=chunk; strncpy(te->file,file,sizeof(te->file)-1); te->dev=d; }
        remaining-=chunk; offset+=chunk;
        if(!async){ while(d->last_used==d->used->idx){ poll_dev(d); usleep(200);} poll_dev(d); }
        if(async && remaining) poll_all();
    }
}

static void cmd_write(const char *file,uint64_t off,int async){ FILE *f=fopen(file,"rb"); if(!f){ perror("打开文件失败"); return;} fseek(f,0,SEEK_END); size_t sz=ftell(f); fclose(f); if(sz%512||off%512){ puts("错误：偏移量和文件大小必须512字节对齐"); return;} submit_rw(g_cur,1,file,off,sz,async); }
static void cmd_read(const char *file,uint64_t off,size_t len,int async){ if(len%512||off%512){ puts("错误：偏移量和长度必须512字节对齐"); return;} submit_rw(g_cur,0,file,off,len,async); }

static void cmd_status(){ poll_all(); for(int i=0;i<task_count;i++) if(!tasks[i].done) printf("待完成请求: id=%u 设备=%s 类型=%s 长度=%u 文件=%s\n", tasks[i].req_id, tasks[i].dev?tasks[i].dev->name:"?", tasks[i].is_write?"写入":"读取", tasks[i].length,tasks[i].file); }

static void show_help(){
    printf("\n=== vblk 虚拟块设备系统 - 多设备CLI ===\n");
    printf("命令列表：\n");
    printf("  create <设备名> <大小> <队列深度>  - 创建新的虚拟块设备\n");
    printf("    示例: create mydev 268435456 16\n");
    printf("  start <设备名>                    - 启动指定设备\n");
    printf("  reconnect <设备名>               - 重连设备（使用已保存的令牌）\n");
    printf("  delete <设备名>                  - 删除设备\n");
    printf("  use <设备名>                     - 切换到指定设备进行IO操作\n");
    printf("  devices                         - 列出所有设备及状态\n");
    printf("\n");
    printf("IO操作命令（需要先用 use 选择设备）：\n");
    printf("  write <文件> <偏移> [async]       - 写入文件数据到设备\n");
    printf("    示例: write data.bin 0\n");
    printf("    示例: write data.bin 4096 async\n");
    printf("  read <输出文件> <偏移> <长度> [async] - 从设备读取数据\n");
    printf("    示例: read output.bin 0 65536\n");
    printf("    示例: read output.bin 4096 8192 async\n");
    printf("\n");
    printf("状态查询：\n");
    printf("  status                          - 显示本地未完成的请求\n");
    printf("  sstatus                         - 显示服务端全局状态\n");
    printf("  help                            - 显示此帮助信息\n");
    printf("  quit                            - 退出程序\n");
    printf("\n");
    printf("重要说明：\n");
    printf("  • 所有偏移量和长度必须512字节对齐\n");
    printf("  • 设备大小必须≥256MB且512字节对齐\n");
    printf("  • 单次IO请求最大64KB，更大的请求会自动拆分\n");
    printf("  • 支持同步和异步IO模式\n");
    printf("  • 设备令牌会自动保存，支持断线重连\n");
    printf("  • 系统具有自适应节流功能，会根据负载自动调整并发度\n");
    printf("\n");
}

static void repl(){
    char line[256];
    while(1){
        if(g_cur && g_cur->ready) poll_all();
        printf("vblk> "); fflush(stdout);
        if(!fgets(line,sizeof(line),stdin)) break;
        if(line[0]=='\n') continue;
        if(strncmp(line,"quit",4)==0 || strncmp(line,"exit",4)==0) break;
        if(strncmp(line,"help",4)==0){ show_help(); continue; }
        if(strncmp(line,"create",6)==0){ char name[64]; size_t size; unsigned depth; if(sscanf(line,"create %63s %zu %u",name,&size,&depth)==3) cmd_create(name,size,depth); else puts("用法: create <设备名> <大小> <队列深度>"); continue; }
        if(strncmp(line,"start",5)==0){ char name[64]; if(sscanf(line,"start %63s",name)==1) cmd_start(name); else puts("用法: start <设备名>"); continue; }
        if(strncmp(line,"reconnect",9)==0){ char name[64]; if(sscanf(line,"reconnect %63s", name)==1) cmd_reconnect(name); else puts("用法: reconnect <设备名>"); continue; }
        if(strncmp(line,"delete",6)==0){ char name[64]; if(sscanf(line,"delete %63s", name)==1) cmd_delete(name); else puts("用法: delete <设备名>"); continue; }
        if(strncmp(line,"use",3)==0){ char name[64]; if(sscanf(line,"use %63s",name)==1){ struct session_dev *d=find_dev(name); if(d){ g_cur=d; printf("已切换到设备: %s\n", name);} else puts("错误：设备未找到"); } continue; }
        if(strncmp(line,"devices",7)==0){ 
            if(g_dev_count==0) {
                puts("当前无设备。使用 'create' 命令创建设备。");
            } else {
                printf("设备列表 (%d个):\n", g_dev_count);
                for(int i=0;i<g_dev_count;i++) printf("  [%d] %s%s (深度=%u 状态=%s)\n", i,g_devs[i].name,(g_cur==&g_devs[i])?" *当前*":"", g_devs[i].depth, g_devs[i].ready?"就绪":"未就绪"); 
            }
            continue; 
        }
        if(strncmp(line,"write",5)==0){ char file[128]; unsigned long off; char mode[16]={0}; if(sscanf(line,"write %127s %lu %15s",file,&off,mode)>=2){ int async=strcmp(mode,"async")==0; cmd_write(file,off,async);} else puts("用法: write <文件> <偏移> [async]"); continue; }
        if(strncmp(line,"read",4)==0){ char file[128]; unsigned long off,len; char mode[16]={0}; if(sscanf(line,"read %127s %lu %lu %15s",file,&off,&len,mode)>=3){ int async=strcmp(mode,"async")==0; cmd_read(file,off,len,async);} else puts("用法: read <输出文件> <偏移> <长度> [async]"); continue; }
        if(strncmp(line,"status",6)==0){ cmd_status(); continue; }
        if(strncmp(line,"sstatus",7)==0){ cmd_status_server(); continue; }
        printf("未知命令: %s", line);
        puts("输入 'help' 查看帮助信息");
    }
}

int main(){ 
    printf("=== vblk 虚拟块设备系统 - 多设备交互CLI ===\n");
    printf("欢迎使用！输入 'help' 查看命令帮助，'quit' 退出程序。\n\n");
    repl(); 
    return 0; 
}
