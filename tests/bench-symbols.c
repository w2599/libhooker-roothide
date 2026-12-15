#include "macho-symbols.h"
#include <assert.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { rows = 32768, width = 48, batch = 1024, samples = 9 };
static struct nlist_64 table[rows];
static char strings[rows][width];
static char queries[batch][width];
static const char *names[batch];
static void *expected[batch], *results[batch];
static const struct mach_header_64 image = {.magic = MH_MAGIC_64};

// 每组预热一次，每次重新构造结果，计时包含整个查表调用。
static void measure(unsigned count, unsigned miss) {
    for (unsigned i = 0; i < count; i++) {
        unsigned r = rows - 1 - (i * 7919u) % rows;
        int absent = miss == 2 || (miss && i % 2);
        snprintf(queries[i], width, "_fixture_%08x_Entry", r + (absent ? rows : 0));
        names[i] = queries[i];
        expected[i] = absent ? NULL : (void *)(uintptr_t)(r + 1);
    }
    uint64_t times[samples] = {0};
    for (unsigned i = 0; i <= samples; i++) {
        memset(results, 0, sizeof(results));
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        LHSearchTable(&image, 0, table, rows, (const char *)strings, sizeof(strings), names, results, count);
        uint64_t delta = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
        assert(!memcmp(results, expected, sizeof(*results) * count));
        if (!i) continue;
        unsigned j = i - 1;
        while (j && times[j - 1] > delta) {
            times[j] = times[j - 1];
            j--;
        }
        times[j] = delta;
    }
    printf("%u %s %.3f us\n", count, (const char *[]){"hits", "mixed", "misses"}[miss], times[samples / 2] / 1e3);
}

// 构造同前缀、同后缀的名字，查询独立复制，避免指针相等捷径。
int main(void) {
    printf("%u symbols, median of %u calls per case\n", rows, samples);
    for (unsigned i = 0; i < rows; i++) {
        snprintf(strings[i] + 1, width - 1, "_fixture_%08x_Entry", i);
        table[i] = (struct nlist_64){.n_un.n_strx = i * width + 1, .n_type = N_SECT, .n_value = i + 1};
    }
    unsigned counts[] = {1, 4, 16, 64, 256, batch};
    for (unsigned i = 0; i < sizeof(counts) / sizeof(*counts); i++)
        for (unsigned miss = 0; miss <= 2; miss++)
            if (counts[i] > 1 || miss != 1) measure(counts[i], miss);
    return 0;
}
