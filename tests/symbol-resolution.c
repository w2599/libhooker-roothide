// 以合成镜像核对本地符号、重导出和缺失项的先后关系，记录查询次数。
#include <assert.h>
#include <dlfcn.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct Fixture {
    struct mach_header_64 header;
    struct segment_command_64 segment;
    struct symtab_command commands;
    struct nlist_64 entry;
    char strings[16];
} fixture;
static int localValue, foreignValue, tableValue;
static unsigned lookups, allocations;
static int failAllocation;

// 同名候选来自其他镜像，只有 own 归当前镜像所有。
static void *fixtureSymbol(void *handle, const char *name) {
    assert(handle == &fixture);
    lookups++;
    if (!strcmp(name, "own")) return &localValue;
    if (!strcmp(name, "missing")) return NULL;
    return &foreignValue;
}

// 普通数据地址仅用于核对归属。
static int fixtureOwner(const void *value, Dl_info *info) {
    info->dli_fbase = value == &localValue ? (void *)&fixture : (void *)&foreignValue;
    return 1;
}

// 只影响候选表分配。
static void *fixtureCalloc(size_t count, size_t size) {
    allocations++;
    return failAllocation ? NULL : calloc(count, size);
}

#define dlsym fixtureSymbol
#define dladdr fixtureOwner
#define calloc fixtureCalloc
#include "dyldSyms-modern.c"
#undef calloc
#undef dladdr
#undef dlsym

// 每轮显式重置计数，确认小批量不需要堆内存。
static void checkBatch(struct libhooker_image *image, size_t count, int fail) {
    const char *names[] = {"_own", "_table", "external", "_external", "_missing", NULL,
                            "_own", "_table", "_table", "external", "_missing"};
    void *expected[] = {&localValue, &tableValue, &foreignValue, &foreignValue, NULL, NULL,
                        &localValue, &tableValue, &tableValue, &foreignValue, NULL};
    void *results[11] = {0};
    failAllocation = fail;
    lookups = allocations = 0;
    assert(LHFindSymbols(image, names, results, count) == (count <= 4));
    assert(!memcmp(expected, results, count * sizeof(void *)));
    assert(allocations == (count > 8));
    assert(lookups == count - (count >= 6) + (fail ? 5 : 0));
}

// 模拟内存符号表与导出表同时包含同一名字，缺少句柄时仍可查表。
int main(void) {
    fixture.header = (struct mach_header_64){.magic = MH_MAGIC_64, .ncmds = 2,
        .sizeofcmds = sizeof(fixture.segment) + sizeof(fixture.commands)};
    fixture.segment = (struct segment_command_64){.cmd = LC_SEGMENT_64, .cmdsize = sizeof(fixture.segment),
        .segname = "__LINKEDIT", .vmaddr = (uintptr_t)&fixture, .filesize = sizeof(fixture)};
    fixture.commands = (struct symtab_command){.cmd = LC_SYMTAB, .cmdsize = sizeof(fixture.commands),
        .symoff = offsetof(struct Fixture, entry), .nsyms = 1, .stroff = offsetof(struct Fixture, strings),
        .strsize = sizeof(fixture.strings)};
    fixture.entry = (struct nlist_64){.n_un.n_strx = 1, .n_type = N_SECT, .n_value = (uintptr_t)&tableValue};
    strcpy(fixture.strings + 1, "_table");
    struct libhooker_image image = {.imageHeader = &fixture, .dyldHandle = &fixture};
    checkBatch(&image, 1, 0);
    checkBatch(&image, 4, 0);
    checkBatch(&image, 8, 0);
    checkBatch(&image, 11, 0);
    checkBatch(&image, 11, 1);
    image.dyldHandle = NULL;
    const char *name = "_table";
    void *result = NULL;
    assert(LHFindSymbols(&image, &name, &result, 1) && result == &tableValue);
    puts("symbol-resolution: priority, call counts and allocation fallback passed");
}
