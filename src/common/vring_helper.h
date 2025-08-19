#pragma once
#include "protocol.h"
#include <stdint.h>

static inline uint16_t vring_next(uint16_t idx, uint16_t size){ return (uint16_t)((idx + 1) % size); }

// 简单映射: 数据缓冲区为 desc_idx * 4096 起始
static inline uint64_t vblk_desc_data_off(uint16_t desc_idx){ return (uint64_t)desc_idx * 4096ULL; }
