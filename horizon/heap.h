/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef POKOPIA_HORIZON_HEAP_H
#define POKOPIA_HORIZON_HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Rights of the game's memory. The GPU reads much of it in place. The driver
 * grants that once, when it imports the heap, so blocks mapped later must
 * bring GPU access themselves: a draw reading a CPU-only block ends the game. */
#if defined(__PROSPERO__)
#define HZN_HEAP_PROTECTION 0x33 /* CPU and GPU, read and write */
#else
#define HZN_HEAP_PROTECTION 0x03
#endif

enum {
    HZN_HEAP_GRANULE = 0x200000,
    HZN_HEAP_SPARSE_GRANULES = 8192,   /* 16 GiB of 2 MiB granules */
    HZN_HEAP_OK = 0,
    HZN_HEAP_INVALID_SIZE = 0xca01,
    HZN_HEAP_OUT_OF_MEMORY = 0xd001,
    HZN_HEAP_INVALID_MEMORY_STATE = 0xd401
};

typedef struct {
    uint64_t base, budget, size;
    int32_t last_host_error;

    /* Private backing ownership. A failed cleanup retains these for retry. */
    void *mapping;
    size_t backing_size;
    int64_t direct_offset;

    /* Z-A (hzn_heap_map): which 2 MiB granules of the alias window are backed, and how many bytes that is. `size`
     * is then the end of the highest backed granule; granules below it may be unbacked (never touched by the game). */
    uint8_t granules[HZN_HEAP_SPARSE_GRANULES / 8];
    uint64_t committed;
} HznHeap;

/* Configure fresh storage. The caller serializes operations and stops all
 * heap users before release. Budget is physical heap space after reserving
 * the host and graphics share. Initialization allocates no host memory. */
bool hzn_heap_init(HznHeap *heap, uint64_t base, uint64_t budget);

/* Horizon SetHeapSize result. The first nonzero size commits at base. Once
 * committed, repeating the size succeeds and any resize is rejected without
 * touching the mapping. out_base is zero on error. */
uint32_t hzn_heap_set_size(HznHeap *heap, uint64_t size, uint64_t *out_base);

/* Z-A: back [offset, offset + size) of the window at base (MapPhysicalMemory), one 2 MiB granule of direct memory
 * at a time, only where not backed yet. Backing is kept for the life of the process. */
uint32_t hzn_heap_map(HznHeap *heap, uint64_t offset, uint64_t size);

/* Drop owned backing, retaining the configuration for reuse. A false result
 * leaves ownership recorded so teardown can be retried. */
bool hzn_heap_release(HznHeap *heap);

#ifdef __cplusplus
}
#endif
#endif
