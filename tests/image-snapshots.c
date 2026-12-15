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
static _Thread_local size_t lastAllocation;

// 地址只作数组标识。
static int fixturePath(const void *address, Dl_info *info) {
    info->dli_fname = address == headers ? "/base" : "/temporary";
    return 1;
}

// 构造低内存条件，不影响测试框架。
static void *fixtureMalloc(size_t size) {
    lastAllocation = size;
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
    assert(!old->packed && lastAllocation == sizeof(*old) + sizeof(char *));
    assert(old->paths[0] == TAILQ_FIRST(&imageRecords)->path);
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
    assert(both->paths[0] == old->paths[0]);
    LHImageRemoved(headers + 1, 0);
    LHImageRemoved(headers, 0);
    assert(!LHAcquireImagePaths() && !strcmp(both->paths[1], "/temporary"));
    assert(same->readers == 2 && !same->packed && both->older == same);
    LHReleaseImagePaths(same);
    LHReleaseImagePaths(both);
    assert(!strcmp(old->paths[0], "/base"));
    LHReleaseImagePaths(old);
    LHReleaseImagePaths(NULL);
}

// 独立副本先建清单，随后借用旧清单并在同一地址重建记录。
static void testPackedSnapshot(void) {
    LHImageAdded(headers, 0);
    size_t count;
    char **copy = LHCopyImagePaths(NULL, &count);
    assert(count == 1 && copy && !strcmp(copy[0], "/base"));
    struct LHImageSnapshot *old = LHAcquireImagePaths();
    assert(old && old->packed && old->paths[0] != copy[0]);
    LHImageRemoved(headers, 0);
    LHImageAdded(headers, 0);
    struct LHImageSnapshot *fresh = LHAcquireImagePaths();
    assert(fresh && !fresh->packed && old->paths[0] != fresh->paths[0]);
    LHImageRemoved(headers, 0);
    LHReleaseImagePaths(fresh);
    assert(!strcmp(old->paths[0], "/base") && !strcmp(copy[0], "/base"));
    LHReleaseImagePaths(old);
    free(copy);
}

// 中间一代先退出，旧读者不能持有在其之后加入的记录。
static void testOverlappingReaders(void) {
    LHImageAdded(headers, 0);
    struct LHImageSnapshot *first = LHAcquireImagePaths();
    LHImageAdded(headers + 1, 0);
    struct LHImageSnapshot *second = LHAcquireImagePaths();
    LHImageRemoved(headers + 1, 0);
    struct LHImageSnapshot *last = LHAcquireImagePaths();
    LHImageRemoved(headers, 0);
    assert(second && !strcmp(second->paths[0], "/base") && !strcmp(second->paths[1], "/temporary"));
    LHReleaseImagePaths(second);
    assert(last && last->older == first && !strcmp(last->paths[0], "/base"));
    assert(first && !first->removed);
    LHReleaseImagePaths(last);
    assert(first->removed && !strcmp(first->paths[0], "/base"));
    LHReleaseImagePaths(first);
    assert(!retiredSnapshots);
}

// 长时间借用旧清单时，后续新增再删除的短期记录不能积压。
static void testUnrelatedChanges(void) {
    LHImageAdded(headers, 0);
    struct LHImageSnapshot *old = LHAcquireImagePaths();
    for (unsigned i = 0; i < 512; i++) {
        LHImageAdded(headers + 1, 0);
        LHImageRemoved(headers + 1, 0);
        assert(retiredSnapshots == old && !old->removed);
    }
    LHImageRemoved(headers, 0);
    assert(old->removed && !strcmp(old->paths[0], "/base"));
    LHReleaseImagePaths(old);
    assert(!retiredSnapshots);
}

// 与增删并发读取，每轮看到的必须是同一时刻的完整清单。
static void *readSnapshots(void *arg) {
    (void)arg;
    for (unsigned i = 0; i < 5000; i++) {
        if (i % 4 == 0) {
            size_t count;
            char **copy = LHCopyImagePaths(NULL, &count);
            assert(copy && (count == 1 || count == 2) && !strcmp(copy[0], "/base"));
            if (count == 2) assert(!strcmp(copy[1], "/temporary"));
            free(copy);
        }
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
    testPackedSnapshot();
    testOverlappingReaders();
    testUnrelatedChanges();
    LHImageAdded(headers, 0);
    pthread_t readers[2];
    for (unsigned i = 0; i < 2; i++) assert(!pthread_create(&readers[i], NULL, readSnapshots, NULL));
    for (unsigned i = 0; i < 2000; i++) {
        LHImageAdded(headers + 1, 0);
        LHImageRemoved(headers + 1, 0);
    }
    for (unsigned i = 0; i < 2; i++) assert(!pthread_join(readers[i], NULL));
    LHImageRemoved(headers, 0);
    assert(!LHAcquireImagePaths() && !retiredSnapshots);
    puts("image-snapshots: reuse, invalidation and concurrent readers passed");
}
