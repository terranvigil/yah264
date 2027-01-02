/*
 * test_hugemem.c - unit test for the large-buffer allocator
 * Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "common/hugemem.h"
#include <stdio.h>
#include <string.h>

int main(void)
{
    const size_t mb2 = (size_t)2 << 20;
    const size_t sizes[] = { 1, 4096, mb2 - 1, mb2, mb2 + 1, 2 * mb2, 2 * mb2 + 4097 };
    enum { N = sizeof(sizes) / sizeof(sizes[0]) };
    int fails = 0;
    for (int round = 0; round < 3; round++) {
        unsigned char *buf[N];
        for (int i = 0; i < N; i++) {
            buf[i] = y264_huge_malloc(sizes[i]);
            if (!buf[i] || (uintptr_t)buf[i] % 64) {
                printf("FAIL: size %zu gave %p\n", sizes[i], (void *)buf[i]);
                return 1;
            }
            memset(buf[i], i + 1, sizes[i]);
        }
        for (int i = 0; i < N; i++) {
            if (buf[i][0] != i + 1 || buf[i][sizes[i] - 1] != i + 1) {
                printf("FAIL: size %zu overwritten\n", sizes[i]);
                fails++;
            }
            y264_huge_free(buf[i]);
        }
    }
    y264_huge_free(NULL);

    /* arrays in one block: aligned, apart, inside it, and fenced under address sanitizer */
    size_t room = 0;
    for (int i = 0; i < N; i++) room += y264_huge_part(sizes[i]);
    uint8_t *block = y264_huge_malloc(room), *at = block;
    if (!block) return 1;
    for (int i = 0; i < N; i++) {
        uint8_t *a = y264_huge_carve(&at, sizes[i]);
        if ((uintptr_t)a % 64 || at < a + sizes[i]) fails++;
        memset(a, i, sizes[i]);
#ifdef Y264_HUGE_ASAN
        if (__asan_address_is_poisoned(a + sizes[i] - 1) || !__asan_address_is_poisoned(a + sizes[i])) fails++;
#endif
    }
    if (at != block + room) fails++;
    y264_huge_free(block);

    /* arrays of all kinds taken and returned in a mixed order, with and without reuse */
    const size_t mix[] = { 100, 32 << 10, (32 << 10) + 1, 700000, mb2, 2 * mb2 - 64, 2 * mb2, 9 * mb2 + 5 };
    enum { LIVE = 90 };
    struct { unsigned char *p; size_t n; } a[LIVE] = { 0 };
    unsigned r = 1;
    for (int k = 0; k < 6000; k++) {
        if (k % 2000 == 500) y264_huge_keep(+1);
        if (k % 2000 == 1500) y264_huge_keep(-1);
        r = r * 1103515245u + 12345u;
        int i = (int)(r >> 16) % LIVE;
        if (a[i].p) {
            if (a[i].p[0] != i || a[i].p[a[i].n / 2] != i || a[i].p[a[i].n - 1] != i) fails++;
            y264_huge_free(a[i].p);
            a[i].p = NULL;
        } else {
            a[i].n = mix[(r >> 8) % 8];
            if (!(a[i].p = y264_huge_malloc(a[i].n)) || (uintptr_t)a[i].p % 64) return 1;
            a[i].p[0] = a[i].p[a[i].n / 2] = a[i].p[a[i].n - 1] = (unsigned char)i;
        }
    }
    for (int i = 0; i < LIVE; i++) y264_huge_free(a[i].p);
#ifdef Y264_HUGE_MMAP
    /* the newest array is kept for its size, no more than is in use, and the last close returns it */
    y264_huge_keep(+1);
    void *one[4];
    for (int i = 0; i < 4; i++) one[i] = y264_huge_malloc(64 << 10);
    for (int i = 1; i < 4; i++) y264_huge_free(one[i]);
    void *again = y264_huge_malloc(64 << 10), *fresh = y264_huge_malloc(64 << 10);
    if (again != one[3] || fresh == one[1] || fresh == one[2]) { printf("FAIL: kept arrays\n"); fails++; }
    y264_huge_free(fresh);
    y264_huge_free(again);
    y264_huge_keep(-1);
    y264_huge_free(one[0]);
    if (msync(one[0], 1, MS_ASYNC) == 0) { printf("FAIL: still mapped\n"); fails++; }
#endif
    if (fails) return 1;
    printf("test_hugemem: all passed\n");
    return 0;
}
