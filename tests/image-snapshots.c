// 只用合成路径测试共享快照，不向系统注册回调。
#include <assert.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct mach_header headers[2];
static int failAllocation;

// 地址只作数组标识。
static int fixturePath(const void *address, Dl_info *info) {
    info->dli_fname = address == headers ? "/base" : "/temporary";
    return 1;
}

// 构造低内存条件，不影响测试框架。
static void *fixtureMalloc(size_t size) {
    return failAllocation ? NULL : malloc(size);
}

#define malloc fixtureMalloc
#define dladdr fixturePath
#define _dyld_register_func_for_add_image(callback) ((void)(callback))
#define _dyld_register_func_for_remove_image(callback) ((void)(callback))
#include "image-registry.c"
#undef _dyld_register_func_for_remove_image
#undef _dyld_register_func_for_add_image
#undef dladdr
#undef malloc

// 快照用例不打开镜像。
struct libhooker_image *LHOpenLoadedImage(const char *path) { (void)path; abort(); }
// 快照用例不关闭镜像。
void LHCloseImage(struct libhooker_image *image) { (void)image; abort(); }

// 旧读者保留完整内容，调用者的可写副本不得反向污染共享清单。
static void testLifetime(void) {
    assert(!LHAcquireImagePaths());
    LHImageAdded(headers, 0);
    failAllocation = 1;
    assert(!LHAcquireImagePaths());
    failAllocation = 0;
    struct LHImageSnapshot *old = LHAcquireImagePaths();
    assert(old && old->readers == 1 && old->count == 1 && !strcmp(old->paths[0], "/base"));
    failAllocation = 1;
    struct LHImageSnapshot *same = LHAcquireImagePaths();
    assert(same == old && old->readers == 2);
    failAllocation = 0;
    size_t count;
    char **copy = LHCopyImagePaths(NULL, &count);
    assert(copy && count == 1);
    copy[0][0] = '!';
    free(copy);
    LHImageAdded(headers + 1, 0);
    struct LHImageSnapshot *both = LHAcquireImagePaths();
    assert(both && both != old && both->readers == 1 && both->count == 2);
    LHImageRemoved(headers + 1, 0);
    LHImageRemoved(headers, 0);
    assert(!LHAcquireImagePaths() && !strcmp(both->paths[1], "/temporary"));
    LHReleaseImagePaths(same);
    LHReleaseImagePaths(both);
    assert(!strcmp(old->paths[0], "/base"));
    LHReleaseImagePaths(old);
    LHReleaseImagePaths(NULL);
}

// 与增删并发读取，每轮看到的必须是同一时刻的完整清单。
static void *readSnapshots(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < 5000; i++) {
        struct LHImageSnapshot *snapshot = LHAcquireImagePaths();
        assert(snapshot && (snapshot->count == 1 || snapshot->count == 2));
        assert(!strcmp(snapshot->paths[0], "/base"));
        if (snapshot->count == 2) assert(!strcmp(snapshot->paths[1], "/temporary"));
        LHReleaseImagePaths(snapshot);
    }
    return NULL;
}

// 两个读者与一个写者共用注册表。
int main(void) {
    testLifetime();
    LHImageAdded(headers, 0);
    pthread_t readers[2];
    for (unsigned i = 0; i < 2; i++) assert(!pthread_create(&readers[i], NULL, readSnapshots, NULL));
    for (unsigned i = 0; i < 2000; i++) {
        LHImageAdded(headers + 1, 0);
        LHImageRemoved(headers + 1, 0);
    }
    for (unsigned i = 0; i < 2; i++) assert(!pthread_join(readers[i], NULL));
    LHImageRemoved(headers, 0);
    assert(!LHAcquireImagePaths());
    puts("image-snapshots: reuse, invalidation and concurrent readers passed");
}
