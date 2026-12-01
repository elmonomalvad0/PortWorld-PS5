// Host test of the PS5 layer: the SDK platform's reserved ranges (ps5platform/shm.h), as ps5_fake.c imitates them.
#pragma once
#include <stddef.h>
#include <stdint.h>
#define PS5_SHM_READ 0x1
#define PS5_SHM_WRITE 0x2
#define PS5_SHM_EXEC 0x4
#define PS5_SHM_NO_PLACE ((int)0x80ff0101)
#define PS5_SHM_BAD_REQUEST ((int)0x80ff0102)
int ps5_vrange_reserve(size_t bytes, void *hint, size_t alignment, void **base);
int ps5_vrange_reserve_at(void *address, size_t bytes);
int ps5_vrange_release(void *base, size_t bytes);
int ps5_vrange_commit(void *address, size_t bytes, int protection);
int ps5_vrange_decommit(void *address, size_t bytes);
struct ps5_shm_stats {
    uint64_t objects, object_bytes;
    uint64_t views, view_bytes;
    uint64_t ranges, range_bytes;
    uint64_t committed_bytes;
};
void ps5_shm_live(struct ps5_shm_stats *stats);   // the imitation reports zeros
