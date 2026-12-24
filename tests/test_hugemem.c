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
    if (fails) return 1;
    printf("test_hugemem: all passed\n");
    return 0;
}
