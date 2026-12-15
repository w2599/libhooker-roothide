// 对比单查、批量和低内存回退，不读取任何真实镜像。
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned allocations;
static int denyAllocation;

// 只拦截查表实现的索引分配。
static void *testCalloc(size_t count, size_t size) {
    allocations++;
    return denyAllocation ? NULL : calloc(count, size);
}

#define calloc testCalloc
#include "macho-symbols.c"
#undef calloc

// 同时覆盖缺失、重复请求、预填值、未对齐表、短串和未终止的表尾。
static void testBatch(size_t count, size_t wanted, int fail) {
    const struct mach_header_64 image = {.magic = MH_MAGIC_64};
    const char strings[] = "\0one\0two\0\0prefix-long\0abcdefgh\0truncated";
    struct nlist_64 table[32] = {
        {.n_un.n_strx = 1, .n_type = N_STAB | N_SECT, .n_value = 1},
        {.n_un.n_strx = 1, .n_type = N_UNDF, .n_value = 2},
        {.n_un.n_strx = 1, .n_type = N_SECT},
        {.n_un.n_strx = 0, .n_type = N_SECT, .n_value = 3},
        {.n_un.n_strx = sizeof(strings) - 1, .n_type = N_SECT, .n_value = 4},
        {.n_un.n_strx = UINT32_MAX, .n_type = N_SECT, .n_value = 5},
        {.n_un.n_strx = 1, .n_type = N_SECT, .n_value = 6},
        {.n_un.n_strx = 5, .n_type = N_SECT, .n_value = 7},
        {.n_un.n_strx = 1, .n_type = N_SECT, .n_value = 8},
        {.n_un.n_strx = 9, .n_type = N_SECT, .n_value = 9},
        {.n_un.n_strx = 10, .n_type = N_SECT, .n_value = 10},
        {.n_un.n_strx = 22, .n_type = N_SECT, .n_value = 11},
        {.n_un.n_strx = 31, .n_type = N_SECT, .n_value = 12},
    };
    unsigned char bytes[1 + sizeof(table)];
    memcpy(bytes + 1, table, sizeof(table));
    const char *names[] = {"one", "two", NULL, "one", "two", "", "prefix", "prefix-long",
                           "abcdefgh", "absent", "truncated", "abc", "two"};
    void *expected[] = {(void *)106, (void *)107, NULL, (void *)106, (void *)42, (void *)109,
                        NULL, (void *)110, (void *)111, NULL, NULL, NULL, (void *)107};
    void *results[sizeof(names) / sizeof(*names)] = {[4] = (void *)42};
    allocations = 0;
    denyAllocation = fail;
    LHSearchTable(&image, 100, (const void *)(bytes + 1), count, strings, sizeof(strings) - 1,
                  names, results, wanted);
    assert(!memcmp(results, expected, wanted * sizeof(*results)));
    assert(allocations == (count >= 16 && wanted > 8));
    // 只剩下一个名字时按原下标回填，保留其他结果。
    results[1] = NULL;
    const char *sparse[] = {"two", "two", NULL, "two"};
    LHSearchTable(&image, 100, (const void *)(bytes + 1), count, strings, sizeof(strings) - 1,
                  sparse, results, 4);
    assert(results[0] == (void *)106 && results[1] == (void *)107 && results[3] == (void *)106);
    for (size_t i = 0; i < wanted; i++) {
        void *one = NULL;
        LHSearchTable(&image, 100, (const void *)(bytes + 1), count, strings, sizeof(strings) - 1,
                      &names[i], &one, 1);
        assert(one == (i == 4 ? (void *)107 : expected[i]));
    }
}

// 大小批量都检查命中和未命中，另行模拟堆分配失败。
int main(void) {
    testBatch(13, 13, 0);
    testBatch(32, 8, 0);
    testBatch(32, 13, 0);
    testBatch(32, 13, 1);
    puts("symbol-table: bounded single, batch and allocation fallback passed");
    return 0;
}
