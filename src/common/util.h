/*
 * util.h
 * ---------------------------------
 * 时间与文件系统相关的通用小工具。
 */
#pragma once
#include <stdint.h>
#include <time.h>

/* 返回当前时间 (毫秒) */
static inline uint64_t now_ms(){
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL;
}

int ensure_dir(const char *path);
