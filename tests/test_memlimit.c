/* Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later */
/* The cgroup memory limit, read from a fake /proc and /sys/fs/cgroup. */
#include "memlimit.h"

#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
static char dir[256];

static const char *at(const char *rel)
{
    static char p[2][512];
    static int k;
    k ^= 1;
    snprintf(p[k], sizeof p[k], "%s/%s", dir, rel);
    return p[k];
}

static void put(const char *rel, const char *text)
{
    FILE *f = fopen(at(rel), "w");
    if (!f) { perror(rel); exit(1); }
    fputs(text, f);
    fclose(f);
}

static void want(const char *name, const char *cgroup, uint64_t v)
{
    put("proc", cgroup);
    uint64_t got = y264_cgroup_mem(at("proc"), dir);
    if (got == v) return;
    printf("FAIL %s: got %llu, want %llu\n", name, (unsigned long long)got, (unsigned long long)v);
    fails++;
}

int main(void)
{
    snprintf(dir, sizeof dir, "%s/y264-memlimit-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    static const char *const d[] = { "a", "a/b", "memory", "memory/c" };
    for (int i = 0; i < 4; i++) mkdir(at(d[i]), 0700);

    want("no limit files", "0::/a/b\n", 0);
    put("memory.max", "8000\n");
    put("a/memory.max", "3000\n");
    put("a/b/memory.max", "max\n");
    want("v2, the parent's limit", "0::/a/b\n", 3000);
    want("v2, a container's own root", "0::/\n", 8000);
    put("a/b/memory.max", "2000\n");
    want("v2, the smallest", "0::/a/b\n", 2000);
    want("v2, a path outside the mount", "0::/x/y\n", 8000);

    put("memory/memory.limit_in_bytes", "9223372036854771712\n");
    put("memory/c/memory.limit_in_bytes", "5000\n");
    want("v1", "9:cpu,cpuacct:/c\n4:memory:/c\n", 5000);
    want("v1, no memory controller", "9:cpu,cpuacct:/c\n", 0);
    want("both", "4:memory:/c\n0::/a\n", 3000);
    want("garbage", "nonsense\n", 0);
    put("memory.max", "-1\n");
    want("a bad limit", "0::/\n", 0);
    if (y264_cgroup_mem(at("absent"), dir)) { printf("FAIL no proc file\n"); fails++; }

    static const char *const rm[] = { "proc", "memory.max", "a/memory.max", "a/b/memory.max",
        "memory/memory.limit_in_bytes", "memory/c/memory.limit_in_bytes",
        "a/b", "a", "memory/c", "memory" };
    for (int i = 0; i < 10; i++) remove(at(rm[i]));
    remove(dir);
    return fails != 0;
}
