// 对比单查、批量和低内存回退，不读取任何真实镜像。
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned allocations;
static size_t allocatedNodes;
static int denyAllocation;

// 只拦截查表实现的索引分配。
static void *testCalloc(size_t count, size_t size) {
    allocations++;
    allocatedNodes = count;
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
    size_t pending = wanted - 2; // 一个空名字和一个预填结果。
    assert(allocations == (count >= 16 && pending > 8));
    if (allocations) assert(allocatedNodes == pending);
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

// 逐字节制造差异，覆盖首尾块重叠、中间区间以及末尾零。
static void testSingleLengths(void) {
    const struct mach_header_64 image = {.magic = MH_MAGIC_64};
    const struct nlist_64 symbol = {.n_un.n_strx = 1, .n_type = N_SECT, .n_value = 123};
    char strings[50] = {0}, query[49] = {0};
    const char *name = query;
    for (size_t bytes = 1; bytes <= sizeof(query); bytes++) {
        memset(query, 'a', bytes - 1);
        memcpy(strings + 1, query, bytes);
        for (size_t i = 0; i <= bytes; i++) {
            if (i < bytes) strings[i + 1] = 'b';
            void *result = NULL;
            LHSearchTable(&image, 0, &symbol, 1, strings, bytes + 1, &name, &result, 1);
            assert(result == (i == bytes ? (void *)123 : NULL));
            if (i < bytes) strings[i + 1] = query[i];
        }
    }
}

// 稀疏请求只为未决项分配空间；长公共前缀、相同尾块及截断表尾都必须精确匹配。
static void testSparse(size_t pending, int sharedPrefix, int fail) {
    enum { rows = 64, slots = 1024, width = 96 };
    const struct mach_header_64 image = {.magic = MH_MAGIC_64};
    struct nlist_64 table[rows] = {0};
    char strings[1 + rows * width] = {0}, labels[rows][width];
    size_t size = 1;
    for (unsigned i = 0; i < rows; i++) {
        int length = snprintf(labels[i], width, "%s%u_%.*s_suffix",
                              sharedPrefix ? "_shared_prefix_longer_than_24_" : "_item_",
                              i, (int)(i % 13), "abcdefghijklm");
        assert(length > 0 && length < width);
        table[i] = (struct nlist_64){.n_un.n_strx = (uint32_t)size, .n_type = N_SECT, .n_value = i + 1};
        memcpy(strings + size, labels[i], (size_t)length + 1);
        size += (size_t)length + 1;
    }
    // 表尾只缺一个零字节。另放一条重复记录，验证优先取前一条。
    size--;
    table[rows - 2].n_un.n_strx = table[0].n_un.n_strx;
    const char *names[slots] = {[0] = labels[0]};
    void *results[slots] = {[0] = (void *)42}, *expected[slots] = {[0] = (void *)42};
    for (size_t i = 0; i < pending; i++) {
        size_t slot = slots - 1 - i * 13;
        unsigned row = i == 0 ? rows - 1 : (unsigned)(i - 1) % 31;
        names[slot] = labels[row];
        if (row != rows - 1) expected[slot] = (void *)(uintptr_t)(row + 1);
    }
    allocations = 0;
    denyAllocation = fail;
    LHSearchTable(&image, 0, table, rows, strings, size, names, results, slots);
    assert(!memcmp(results, expected, sizeof(results)));
    assert(allocations == (pending > 8));
    if (allocations) assert(allocatedNodes == pending);
}

// 大小批量都检查命中和未命中，另行模拟堆分配失败。
int main(void) {
    testSingleLengths();
    testBatch(13, 13, 0);
    testBatch(32, 8, 0);
    testBatch(32, 13, 0);
    testBatch(32, 13, 1);
    for (int shared = 0; shared <= 1; shared++) {
        testSparse(1, shared, 0);
        testSparse(2, shared, 0);
        testSparse(8, shared, 0);
        testSparse(9, shared, 0);
        testSparse(64, shared, 0);
        testSparse(64, shared, 1);
    }
    puts("symbol-table: bounded single, batch and allocation fallback passed");
    return 0;
}
