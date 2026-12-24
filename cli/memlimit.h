/* Copyright (c) 2026, the yah264 authors
 * SPDX-License-Identifier: GPL-2.0-or-later */
/* The memory limit of this process's cgroup, which is what a container runs
 * under. The physical RAM a container sees is the whole machine's. */
#ifndef Y264_CLI_MEMLIMIT_H
#define Y264_CLI_MEMLIMIT_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* a limit file's bytes, or 0 for "max", no file or garbage */
static inline uint64_t y264_memlimit_file(const char *path)
{
    unsigned long long v = 0;
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char s[32] = "";
    if (!fgets(s, sizeof s, f) || s[0] < '0' || s[0] > '9' || sscanf(s, "%llu", &v) != 1) v = 0;
    fclose(f);
    return v;
}

/* Smallest limit from this process's cgroup up to the root, 0 = none.
 * proc is /proc/self/cgroup and root /sys/fs/cgroup, except in the test. */
static inline uint64_t y264_cgroup_mem(const char *proc, const char *root)
{
    FILE *f = fopen(proc, "r");
    if (!f) return 0;
    char line[4096];
    uint64_t best = 0;
    while (fgets(line, sizeof line, f)) {       /* id:controllers:path */
        line[strcspn(line, "\n")] = '\0';
        char *ctl = strchr(line, ':'), *cg = ctl ? strchr(ctl + 1, ':') : NULL;
        if (!cg) continue;
        *ctl++ = '\0';
        *cg++ = '\0';
        int v2 = !strcmp(line, "0") && !*ctl;
        if (!v2 && strcmp(ctl, "memory")) continue;
        for (;;) {
            char path[4600];
            snprintf(path, sizeof path, "%s%s%s/%s", root, v2 ? "" : "/memory", cg,
                     v2 ? "memory.max" : "memory.limit_in_bytes");
            uint64_t v = y264_memlimit_file(path);
            if (v && (!best || v < best)) best = v;
            char *slash = strrchr(cg, '/');
            if (!slash) break;
            *slash = '\0';
        }
    }
    fclose(f);
    return best;
}

#endif
