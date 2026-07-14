/*
* task.c
* DPU Binary for Page Migration (Batch Processing)
*/
#include <stdint.h>
#include <stdio.h>
#include <defs.h>
#include <mram.h>
#include <alloc.h>
#include <perfcounter.h>
#include <barrier.h>
#include "common.h"

#define STEP_SIZE 2048
#define CMD_BATCH_SIZE 128

__host dpu_arguments_t DPU_INPUT_ARGUMENTS;
__host dpu_results_t DPU_RESULTS;

// Sized to cover the largest batch the host could push in one wave.
// For ZONE_MB=32 (8192 pages), 8192 lets BATCH_SIZE=8192 act as an
// 'infinite-batch' mode with one command per base page.
#ifndef DPU_CMD_BUFFER_MAX
#define DPU_CMD_BUFFER_MAX 8192
#endif
__mram_noinit copy_cmd_t DPU_CMD_BUFFER[DPU_CMD_BUFFER_MAX];

#define FAKE_HEAP_SIZE (32 * 1024 * 1024)
#define FAKE_HEAP_MASK (FAKE_HEAP_SIZE - 1)
__mram_noinit uint8_t MRAM_FAKE_HEAP[FAKE_HEAP_SIZE];

BARRIER_INIT(my_barrier, NR_TASKLETS);

void __attribute__((noinline)) move_page(uint32_t src_offset, uint32_t dst_offset, uint8_t *buf) {
    for (int i = 0; i < (PAGE_SIZE / STEP_SIZE); i++) {
        uint32_t safe_src = (src_offset + i * STEP_SIZE) & FAKE_HEAP_MASK;
        uint32_t safe_dst = (dst_offset + i * STEP_SIZE) & FAKE_HEAP_MASK;
        mram_read(&MRAM_FAKE_HEAP[safe_src], buf, STEP_SIZE);
        mram_write(buf, &MRAM_FAKE_HEAP[safe_dst], STEP_SIZE);
    }
}

int main() {
    unsigned int tasklet_id = me();

    if (tasklet_id == 0) {
        mem_reset();
        perfcounter_config(COUNT_CYCLES, true);
    }
    barrier_wait(&my_barrier);

    perfcounter_t start_time = perfcounter_get();

    uint32_t total_pages = DPU_INPUT_ARGUMENTS.nr_pages;

    // Remainder-based work distribution for optimal load balance
    uint32_t base = total_pages / NR_TASKLETS;
    uint32_t remainder = total_pages % NR_TASKLETS;
    uint32_t start_idx, end_idx;
    if (tasklet_id < remainder) {
        start_idx = tasklet_id * (base + 1);
        end_idx   = start_idx + (base + 1);
    } else {
        start_idx = tasklet_id * base + remainder;
        end_idx   = start_idx + base;
    }

    // Per-tasklet WRAM buffers
    uint8_t *page_buf = (uint8_t *)mem_alloc(STEP_SIZE);
    copy_cmd_t *cmd_buf = (copy_cmd_t *)mem_alloc(CMD_BATCH_SIZE * sizeof(copy_cmd_t));

    // Process commands in batches to reduce MRAM read overhead
    uint32_t curr = start_idx;
    while (curr < end_idx) {
        uint32_t remaining = end_idx - curr;
        uint32_t batch_len = (remaining >= CMD_BATCH_SIZE) ? CMD_BATCH_SIZE : remaining;

        // Batch-read commands from MRAM into WRAM
        mram_read(&DPU_CMD_BUFFER[curr], cmd_buf, batch_len * sizeof(copy_cmd_t));

        for (uint32_t i = 0; i < batch_len; i++)
            move_page(cmd_buf[i].src_offset, cmd_buf[i].dst_offset, page_buf);

        curr += batch_len;
    }

    barrier_wait(&my_barrier);

    perfcounter_t end_time = perfcounter_get();

    if (tasklet_id == 0)
        DPU_RESULTS.cycles = (uint64_t)(end_time - start_time);

    return 0;
}