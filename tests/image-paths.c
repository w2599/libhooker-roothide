// 用模拟的加载通知核对路径快照，不向宿主 dyld 注册回调。
#include <assert.h>
#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "dyldSyms.h"

static const char *mockPath;
static int denyAllocation;
static unsigned allocations;
static void (*onAllocation)(void);
static void (*addImage)(const struct mach_header *, intptr_t);
static void (*removeImage)(const struct mach_header *, intptr_t);

// 返回测试指定的路径，地址只用于判等。
static int testAddress(const void *header, Dl_info *info) {
    info->dli_fname = mockPath;
    return header != NULL;
}

// 在两次加锁之间模拟清单变化，验证重新分配与空表处理。
static void *testMalloc(size_t size) {
    allocations++;
    if (denyAllocation) return NULL;
    if (onAllocation) {
        void (*action)(void) = onAllocation;
        onAllocation = NULL;
        action();
    }
    return malloc(size);
}

#define _dyld_register_func_for_add_image(callback) (addImage = (callback))
#define _dyld_register_func_for_remove_image(callback) (removeImage = (callback))
#define dladdr testAddress
#define malloc testMalloc
#include "image-registry.c"
#undef malloc
#undef dladdr
#undef _dyld_register_func_for_remove_image
#undef _dyld_register_func_for_add_image

enum { images = 4096 };
static struct mach_header headers[images];
static struct libhooker_image opened;
static unsigned closes;

// 模拟打开首条路径，确认未持有清单锁。
struct libhooker_image *LHOpenLoadedImage(const char *path) {
    assert(!pthread_mutex_trylock(&imageLock));
    pthread_mutex_unlock(&imageLock);
    assert(!strcmp(path, mockPath));
    return &opened;
}

// 仅应在返回的镜像与请求地址不同时释放引用。
void LHCloseImage(struct libhooker_image *image) {
    assert(image == &opened);
    closes++;
}

// 追加同一地址的第二条记录。
static void appendPath(void) {
    mockPath = "/longer/second";
    addImage(headers, 0);
}

// 移除唯一记录。
static void removePath(void) {
    removeImage(headers, 0);
}

// 常规路径不分配，超过栈缓冲区时重试，丢失记录或分配失败时返回空。
static void testOpen(void) {
    char path[PATH_MAX + 1];
    memset(path, 'a', sizeof(path));
    path[PATH_MAX - 1] = 0;
    mockPath = path;
    addImage(headers, 0);
    appendPath();
    mockPath = path;
    opened.imageHeader = headers;
    allocations = 0;
    denyAllocation = 1;
    assert(!LHOpenImageForHeader(NULL) && !LHOpenImageForHeader(&headers[1]));
    assert(LHOpenImageForHeader(headers) == &opened && !closes);
    opened.imageHeader = &headers[1];
    assert(!LHOpenImageForHeader(headers) && closes == 1 && !allocations);
    size_t count = 42;
    assert(!LHCopyImagePaths(headers, &count) && !count);
    denyAllocation = 0;
    removePath();
    removePath();

    path[PATH_MAX - 1] = 'a';
    path[PATH_MAX] = 0;
    addImage(headers, 0);
    opened.imageHeader = headers;
    allocations = 0;
    assert(LHOpenImageForHeader(headers) == &opened && allocations == 1);
    denyAllocation = 1;
    assert(!LHOpenImageForHeader(headers));
    denyAllocation = 0;
    onAllocation = removePath;
    assert(!LHOpenImageForHeader(headers) && !onAllocation);
}

// 检查同名记录顺序、删除、空表以及返回值与内部记录的独立性。
static void testChanges(void) {
    size_t count = 99;
    assert(!LHCopyImagePaths(NULL, &count) && !count);
    mockPath = "/first";
    addImage(headers, 0);
    onAllocation = appendPath;
    char **paths = LHCopyImagePaths(headers, &count);
    assert(count == 2 && !strcmp(paths[0], "/first") && !strcmp(paths[1], "/longer/second"));
    removePath();
    assert(!strcmp(paths[0], "/first"));
    free(paths);
    paths = LHCopyImagePaths(NULL, &count);
    assert(count == 1 && !strcmp(paths[0], "/longer/second"));
    free(paths);
    onAllocation = removePath;
    assert(!LHCopyImagePaths(NULL, &count) && !count);
    removePath();
}

// 在合成清单上打乱单条查询的顺序，并核对全部路径及移除后的状态。
int main(int argc, char **argv) {
    testChanges();
    int benchmark = argc == 2 && !strcmp(argv[1], "--bench");
    if (!benchmark) testOpen();
    char labels[images][32];
    for (unsigned i = 0; i < images; i++) {
        snprintf(labels[i], sizeof(labels[i]), "/fixture/path/%u", i);
        mockPath = labels[i];
        addImage(&headers[i], 0);
    }
    size_t count;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i = 0; i < images; i++) {
        unsigned slot = (i * 97u) % images;
        char **paths = LHCopyImagePaths(&headers[slot], &count);
        assert(count == 1 && !strcmp(paths[0], labels[slot]));
        free(paths);
    }
    uint64_t selected = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i = 0; i < images; i++) {
        unsigned slot = (i * 97u) % images;
        mockPath = labels[slot];
        opened.imageHeader = &headers[slot];
        assert(LHOpenImageForHeader(&headers[slot]) == &opened);
    }
    uint64_t first = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned pass = 0; pass < (benchmark ? 100u : 1u); pass++) {
        char **paths = LHCopyImagePaths(NULL, &count);
        assert(count == images);
        for (unsigned i = 0; i < images; i++) assert(!strcmp(paths[i], labels[i]));
        free(paths);
    }
    uint64_t all = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    for (unsigned i = 0; i < images; i++) {
        unsigned slot = (i * 97u) % images;
        removeImage(&headers[slot], 0);
        assert(!LHCopyImagePaths(&headers[slot], &count) && !count);
    }
    assert(!LHCopyImagePaths(NULL, &count) && !count);
    if (benchmark) printf("%u selected %.3f ms, first path %.3f ms, 100 snapshots %.3f ms\n",
                          images, selected / 1e6, first / 1e6, all / 1e6);
    else puts("image-registry: ordering, resizing and removal passed");
    return 0;
}
