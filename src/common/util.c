/*
 * util.c
 * ---------------------------------
 * 提供通用辅助函数：
 *  - ensure_dir: 若目录不存在则创建
 */
#include "util.h"
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>

int ensure_dir(const char *path){
    struct stat st;
    if(stat(path,&st)==0){
        if(S_ISDIR(st.st_mode)) return 0;
        errno=ENOTDIR; return -1;
    }
    if(mkdir(path,0755)<0){ perror("mkdir"); return -1; }
    return 0;
}
