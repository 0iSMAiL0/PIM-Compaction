#ifndef COMMON_H
#define COMMON_H

#include <stdint.h>

#define PAGE_SIZE 4096
#define OP_COMPACT 0

#ifndef NR_DPUS
#define NR_DPUS 8
#endif

typedef struct {
    uint32_t src_offset;
    uint32_t dst_offset;
} copy_cmd_t;

typedef struct {
    uint32_t nr_pages;
    uint32_t operation;
} dpu_arguments_t;

typedef struct {
    uint64_t cycles;
} dpu_results_t;

#endif
