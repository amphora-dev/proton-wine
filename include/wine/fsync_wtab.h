/*
 * Shared lock-free bitmap multi-wait table for Android fsync
 *
 * Copyright (C) 2026 Amphora Contributors
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#ifndef __WINE_FSYNC_WTAB_H
#define __WINE_FSYNC_WTAB_H

#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FSYNC_WT_SLOTS   2048
#define FSYNC_WT_WORDS   (FSYNC_WT_SLOTS / 64)
#define FSYNC_WT_BUCKETS 2048
#define FSYNC_WT_MASK    (FSYNC_WT_BUCKETS - 1)

struct fsync_wt_slot
{
    uint64_t owner; /* 0 = free; ((uint64_t)win_pid << 32) | (uint32_t)win_tid */
    uint32_t futex; /* monotonic wakeup sequence counter */
    uint32_t pad;
} __attribute__((aligned(64)));

struct fsync_wtab
{
    struct fsync_wt_slot slots[FSYNC_WT_SLOTS];
    uint64_t buckets[FSYNC_WT_BUCKETS][FSYNC_WT_WORDS];
};

static inline unsigned int fsync_wt_bucket( unsigned int shm_idx )
{
    return shm_idx & FSYNC_WT_MASK;
}

static inline int fsync_wt_futex_wake( void *addr, int count )
{
    return syscall( __NR_futex, addr, 1 /* FUTEX_WAKE */, count, NULL, NULL, 0 );
}

static inline void fsync_wt_wake_bucket( struct fsync_wtab *wtab, unsigned int shm_idx )
{
    unsigned int w;
    uint64_t *words;

    if (!wtab || !shm_idx) return;

    /* Dekker fence: ensures preceding shm state write (even plain stores or ARMv8 STLR)
     * is globally visible before scanning bucket waiter bits. */
    __atomic_thread_fence( __ATOMIC_SEQ_CST );

    words = wtab->buckets[fsync_wt_bucket( shm_idx )];
    for (w = 0; w < FSYNC_WT_WORDS; ++w)
    {
        uint64_t mask = __atomic_load_n( &words[w], __ATOMIC_RELAXED );
        while (mask)
        {
            unsigned int bit = __builtin_ctzll( mask );
            unsigned int slot = (w << 6) + bit;
            mask &= mask - 1;
            __atomic_fetch_add( &wtab->slots[slot].futex, 1, __ATOMIC_SEQ_CST );
            fsync_wt_futex_wake( &wtab->slots[slot].futex, 1 );
        }
    }
}

static inline void fsync_wt_clear_slot_bits( struct fsync_wtab *wtab, unsigned int slot )
{
    unsigned int word = slot >> 6;
    uint64_t bit = (uint64_t)1 << (slot & 63);
    unsigned int b;

    for (b = 0; b < FSYNC_WT_BUCKETS; ++b)
    {
        if (__atomic_load_n( &wtab->buckets[b][word], __ATOMIC_RELAXED ) & bit)
            __atomic_fetch_and( &wtab->buckets[b][word], ~bit, __ATOMIC_RELEASE );
    }
}

static inline void fsync_wt_release_slot( struct fsync_wtab *wtab, int slot )
{
    if (!wtab || slot < 0 || slot >= FSYNC_WT_SLOTS) return;
    fsync_wt_clear_slot_bits( wtab, (unsigned int)slot );
    __atomic_store_n( &wtab->slots[slot].owner, 0, __ATOMIC_RELEASE );
}

static inline void fsync_wt_cleanup_process( struct fsync_wtab *wtab, uint32_t win_pid )
{
    unsigned int s;

    if (!wtab || !win_pid) return;
    for (s = 0; s < FSYNC_WT_SLOTS; ++s)
    {
        uint64_t owner = __atomic_load_n( &wtab->slots[s].owner, __ATOMIC_ACQUIRE );
        if ((uint32_t)(owner >> 32) == win_pid)
        {
            fsync_wt_clear_slot_bits( wtab, s );
            __atomic_store_n( &wtab->slots[s].owner, 0, __ATOMIC_RELEASE );
        }
    }
}

#endif /* __WINE_FSYNC_WTAB_H */
