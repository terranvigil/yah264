/*
 * hugemem.h - large buffers on 2 MB pages where the system allows it
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * On Linux a buffer of 2 MB or more is its own mapping: 2 MB aligned heap
 * blocks doubled peak memory when one process opened many encoders in turn.
 * Address sanitizer builds stay on the heap, for its bounds checks.
 */
#ifndef YAH264_HUGEMEM_H
#define YAH264_HUGEMEM_H

#include <stdint.h>
#include <stdlib.h>

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define Y264_HUGE_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__) && !defined(Y264_HUGE_ASAN)
#define Y264_HUGE_ASAN 1
#endif
#ifdef Y264_HUGE_ASAN
#include <sanitizer/asan_interface.h>
#endif
#if defined(__linux__) && !defined(Y264_HUGE_ASAN)
#define Y264_HUGE_MMAP 1
#include <sys/mman.h>
#include <unistd.h>
#endif

#define Y264_HUGE_HDR 64    /* before the buffer: the mapping's length, 0 for heap memory */

/* Between keep(+1) and keep(-1), arrays from 32 KB to 2 MB share 2 MB pages, and
 * a freed one waits for the next request of its size, with its old contents.
 * Costs memory on small pictures. Linux only. */
void  y264_huge_keep(int delta);
void *y264_huge_pool_get(size_t bytes);     /* NULL when the pool doesn't take it */
int   y264_huge_pool_put(void *buf);        /* 0 when it isn't the pool's */

/* 64-byte aligned; release with y264_huge_free() */
static inline void *y264_huge_malloc(size_t bytes)
{
#ifdef Y264_HUGE_MMAP
    const size_t huge = (size_t)2 << 20;
    if (bytes >= huge) {
        /* the header gets its own small page, so an unused buffer costs no huge page */
        size_t page = (size_t)sysconf(_SC_PAGESIZE);
        size_t len = (bytes + page - 1) & ~(page - 1);
        char *map = mmap(NULL, len + huge, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (map == MAP_FAILED) return NULL;
        char *buf = (char *)(((uintptr_t)map + page + huge - 1) & ~(uintptr_t)(huge - 1));
        size_t head = (size_t)(buf - page - map), tail = huge - page - head;
        if (head) munmap(map, head);
        if (tail) munmap(buf + len, tail);
        madvise(buf - page, page + len, MADV_HUGEPAGE);    /* all of it: a part would split the mapping */
        *(size_t *)(buf - Y264_HUGE_HDR) = page + len;
        return buf;
    }
#endif
    void *p = y264_huge_pool_get(bytes);
    if (p) return p;
    if (posix_memalign(&p, 64, bytes + Y264_HUGE_HDR) != 0) return NULL;
    *(size_t *)p = 0;
    return (char *)p + Y264_HUGE_HDR;
}

static inline void y264_huge_free(void *buf)
{
    if (!buf || y264_huge_pool_put(buf)) return;
    char *hdr = (char *)buf - Y264_HUGE_HDR;
#ifdef Y264_HUGE_MMAP
    size_t len = *(size_t *)hdr;
    if (len) {
        munmap((char *)buf - (size_t)sysconf(_SC_PAGESIZE), len);
        return;
    }
#endif
    free(hdr);
}

/* The room an array takes in a shared block: 64-byte aligned, and address
 * sanitizer builds add a gap that reports an overrun. */
static inline size_t y264_huge_part(size_t bytes)
{
#ifdef Y264_HUGE_ASAN
    bytes += 64;
#endif
    return (bytes + 63) & ~(size_t)63;
}

/* an array of `bytes` at *at, which moves past it */
static inline void *y264_huge_carve(uint8_t **at, size_t bytes)
{
    uint8_t *p = *at;
    *at += y264_huge_part(bytes);
#ifdef Y264_HUGE_ASAN
    ASAN_POISON_MEMORY_REGION(p + bytes, (size_t)(*at - p) - bytes);
#endif
    return p;
}

#endif
