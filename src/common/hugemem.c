/*
 * hugemem.c - smaller arrays on shared 2 MB pages, reused while a large picture is coded
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "common/hugemem.h"

#ifdef Y264_HUGE_MMAP
#include <pthread.h>
#include <string.h>

#define LEAST ((size_t)32 << 10)
#define HUGE  ((size_t)2 << 20)     /* from here an array has its own mapping */
#define BLOCK ((size_t)16 << 20)
#define BLOCKS_MAX 1024
#define KEPT_MAX   1024

static pthread_mutex_t g_mx = PTHREAD_MUTEX_INITIALIZER;
static struct {
    char *mem;
    size_t used;
    int live;
    uint32_t len[BLOCK / LEAST];    /* by offset / LEAST */
} g_block[BLOCKS_MAX];              /* arrays are cut from the last one */
static struct { char *buf; size_t len; } g_kept[KEPT_MAX];  /* oldest first */
static int g_nblock, g_nkept, g_users;
static size_t g_kept_bytes, g_out_bytes;

static char *cut(size_t len)
{
    if (!g_nblock || g_block[g_nblock - 1].used + len > BLOCK) {
        char *mem = g_nblock < BLOCKS_MAX ? y264_huge_malloc(BLOCK) : NULL;
        if (!mem) return NULL;
        g_block[g_nblock].mem = mem;
        g_block[g_nblock].used = 0;
        g_block[g_nblock++].live = 0;
    }
    int i = g_nblock - 1;
    size_t at = g_block[i].used;
    g_block[i].len[at / LEAST] = (uint32_t)len;
    g_block[i].used += len;
    g_block[i].live++;
    return g_block[i].mem + at;
}

/* the block `buf` lies in, or -1 */
static int find(const void *buf)
{
    for (int i = g_nblock - 1; i >= 0; i--)
        if ((uintptr_t)buf - (uintptr_t)g_block[i].mem < BLOCK) return i;
    return -1;
}

static void release(int i)
{
    if (--g_block[i].live) return;
    char *mem = g_block[i].mem;
    memmove(g_block + i, g_block + i + 1, (size_t)(--g_nblock - i) * sizeof *g_block);
    munmap(mem - sysconf(_SC_PAGESIZE), *(size_t *)(void *)(mem - Y264_HUGE_HDR));
}

static char *unkeep(int i)
{
    char *buf = g_kept[i].buf;
    g_kept_bytes -= g_kept[i].len;
    memmove(g_kept + i, g_kept + i + 1, (size_t)(--g_nkept - i) * sizeof *g_kept);
    return buf;
}

void *y264_huge_pool_get(size_t bytes)
{
    size_t len = (bytes + 63) & ~(size_t)63;
    char *buf = NULL;
    if (len < LEAST || len >= HUGE) return NULL;
    pthread_mutex_lock(&g_mx);
    for (int i = g_nkept - 1; i >= 0 && !buf; i--)
        if (g_kept[i].len == len) buf = unkeep(i);
    if (!buf && g_users) buf = cut(len);
    if (buf) g_out_bytes += len;
    pthread_mutex_unlock(&g_mx);
    return buf;
}

int y264_huge_pool_put(void *buf)
{
    pthread_mutex_lock(&g_mx);
    int i = find(buf);
    if (i >= 0) {
        size_t len = g_block[i].len[(size_t)((char *)buf - g_block[i].mem) / LEAST];
        g_out_bytes -= len;
        if (g_users) {
            if (g_nkept == KEPT_MAX) release(find(unkeep(0)));
            g_kept[g_nkept].buf = buf;
            g_kept[g_nkept++].len = len;
            g_kept_bytes += len;
            /* never keep more than is in use */
            while (g_kept_bytes > g_out_bytes) release(find(unkeep(0)));
        } else {
            release(i);
        }
    }
    pthread_mutex_unlock(&g_mx);
    return i >= 0;
}

void y264_huge_keep(int delta)
{
    pthread_mutex_lock(&g_mx);
    g_users += delta;
    while (!g_users && g_nkept) release(find(unkeep(0)));
    pthread_mutex_unlock(&g_mx);
}
#else
void *y264_huge_pool_get(size_t bytes) { (void)bytes; return NULL; }
int   y264_huge_pool_put(void *buf) { (void)buf; return 0; }
void  y264_huge_keep(int delta) { (void)delta; }
#endif
