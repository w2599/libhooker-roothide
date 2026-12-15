// 只保存已加载镜像的路径，查询时持有独立副本并在锁外取得 dyld 引用。
#include "dyldSyms.h"
#include <dlfcn.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/queue.h>

struct LHImageRecord {
    const void *header;
    TAILQ_ENTRY(LHImageRecord) order;
    STAILQ_ENTRY(LHImageRecord) bucket;
    size_t pathSize;
    char path[];
};

static TAILQ_HEAD(, LHImageRecord) imageRecords = TAILQ_HEAD_INITIALIZER(imageRecords);
enum { LHImageBucketBits = 9 };
static STAILQ_HEAD(LHImageBucket, LHImageRecord) imageBuckets[1u << LHImageBucketBits];
static size_t imageCount, imageBytes;
static pthread_mutex_t imageLock = PTHREAD_MUTEX_INITIALIZER;
static struct LHImageSnapshot *currentSnapshot;

// 持锁摘下旧清单。还有读者时由最后一个读者在锁外释放。
static struct LHImageSnapshot *LHInvalidateSnapshot(void) {
    struct LHImageSnapshot *old = currentSnapshot;
    currentSnapshot = NULL;
    return old && !old->readers ? old : NULL;
}

// 只用地址计算桶号，不读取镜像内存。
static struct LHImageBucket *LHBucketForHeader(const void *header) {
    uint64_t hash = (uintptr_t)header * UINT64_C(0x9e3779b97f4a7c15);
    return &imageBuckets[hash >> (64 - LHImageBucketBits)];
}

// dyld 通知期间复制路径，分配和 dyld 查询均在进入本地锁前完成。
static void LHImageAdded(const struct mach_header *header, intptr_t slide) {
    (void)slide;
    Dl_info info = {0};
    if (!dladdr(header, &info) || !info.dli_fname) return;
    size_t length = strlen(info.dli_fname);
    if (length > SIZE_MAX - sizeof(struct LHImageRecord) - 1) return;
    struct LHImageRecord *record = malloc(sizeof(*record) + length + 1);
    if (!record) return;
    record->header = header;
    record->pathSize = length + 1;
    memcpy(record->path, info.dli_fname, record->pathSize);
    struct LHImageBucket *bucket = LHBucketForHeader(header);
    pthread_mutex_lock(&imageLock);
    if (imageBytes > SIZE_MAX - sizeof(char *) - record->pathSize) {
        pthread_mutex_unlock(&imageLock);
        free(record);
        return;
    }
    if (STAILQ_EMPTY(bucket)) STAILQ_INIT(bucket);
    STAILQ_INSERT_TAIL(bucket, record, bucket);
    TAILQ_INSERT_TAIL(&imageRecords, record, order);
    imageBytes += sizeof(char *) + record->pathSize;
    imageCount++;
    struct LHImageSnapshot *unused = LHInvalidateSnapshot();
    pthread_mutex_unlock(&imageLock);
    if (unused) free(unused);
}

// 按加载顺序移除记录，释放内存不占用本地锁。
static void LHImageRemoved(const struct mach_header *header, intptr_t slide) {
    (void)slide;
    struct LHImageBucket *bucket = LHBucketForHeader(header);
    struct LHImageRecord *removed, *previous = NULL;
    struct LHImageSnapshot *unused = NULL;
    pthread_mutex_lock(&imageLock);
    STAILQ_FOREACH(removed, bucket, bucket) {
        if (removed->header == header) break;
        previous = removed;
    }
    if (removed) {
        if (previous) STAILQ_REMOVE_AFTER(bucket, previous, bucket);
        else STAILQ_REMOVE_HEAD(bucket, bucket);
        TAILQ_REMOVE(&imageRecords, removed, order);
        imageBytes -= sizeof(char *) + removed->pathSize;
        imageCount--;
        unused = LHInvalidateSnapshot();
    }
    pthread_mutex_unlock(&imageLock);
    if (unused) free(unused);
    free(removed);
}

// 构造阶段注册，避免首次查询的初始化锁与并发 dyld 构造函数互相等待。
__attribute__((constructor)) static void LHInitializeImageRegistry(void) {
    _dyld_register_func_for_remove_image(LHImageRemoved);
    _dyld_register_func_for_add_image(LHImageAdded);
}

// 调用者持锁。仅在清单变化后的首次全局查询时复制一次路径。
static void LHFillSnapshot(struct LHImageSnapshot *snapshot) {
    snapshot->bytes = imageBytes;
    char *next = (char *)(snapshot->paths + imageCount);
    struct LHImageRecord *record;
    size_t i = 0;
    TAILQ_FOREACH(record, &imageRecords, order) {
        snapshot->paths[i++] = next;
        memcpy(next, record->path, record->pathSize);
        next += record->pathSize;
    }
    snapshot->count = i;
}

// 锁外申请空间。并发构建时复用最先发布的清单，不持锁调用分配器或 dyld。
struct LHImageSnapshot *LHAcquireImagePaths(void) {
    struct LHImageSnapshot *pending = NULL;
    size_t capacity = 0;
    for (;;) {
        pthread_mutex_lock(&imageLock);
        size_t needed = imageBytes;
        if (!currentSnapshot && pending && needed && needed <= capacity) {
            LHFillSnapshot(pending);
            pending->readers = 0;
            currentSnapshot = pending;
            pending = NULL;
        }
        struct LHImageSnapshot *snapshot = currentSnapshot;
        if (snapshot) snapshot->readers++;
        pthread_mutex_unlock(&imageLock);
        if (pending) free(pending);
        if (snapshot || !needed) return snapshot;
        if (needed > SIZE_MAX - sizeof(*pending)) return NULL;
        pending = malloc(sizeof(*pending) + needed);
        if (!pending) return NULL;
        capacity = needed;
    }
}

// 当前清单留给下一次查询，失效的清单在最后一次归还时回收。
void LHReleaseImagePaths(struct LHImageSnapshot *snapshot) {
    if (!snapshot) return;
    pthread_mutex_lock(&imageLock);
    snapshot->readers--;
    bool unused = snapshot->readers == 0 && snapshot != currentSnapshot;
    pthread_mutex_unlock(&imageLock);
    if (unused) free(snapshot);
}

// 需要独立副本的调用者在锁外批量复制字符串，并重建副本内的路径指针。
static char **LHCopyAllPaths(size_t *count) {
    char **paths = NULL;
    size_t capacity = 0;
    for (;;) {
        struct LHImageSnapshot *snapshot = LHAcquireImagePaths();
        if (!snapshot) {
            free(paths);
            return NULL;
        }
        if (paths && capacity >= snapshot->bytes) {
            size_t n = snapshot->count;
            char *data = (char *)(paths + n);
            const char *source = (const char *)(snapshot->paths + n);
            memcpy(data, source, snapshot->bytes - n * sizeof(*paths));
            for (size_t i = 0; i < n; i++) paths[i] = data + (snapshot->paths[i] - source);
            LHReleaseImagePaths(snapshot);
            *count = n;
            return paths;
        }
        capacity = snapshot->bytes;
        LHReleaseImagePaths(snapshot);
        free(paths);
        paths = malloc(capacity);
        if (!paths) return NULL;
    }
}

// 调用者持锁。指针从前往后写，字符串从末尾往前写，一次遍历即可复制并统计所需空间。
static size_t LHCollectHeaderPaths(const void *header, char **paths, size_t capacity,
                                   size_t *count, bool firstOnly) {
    size_t needed = 0, end = capacity, matches = 0;
    struct LHImageRecord *record;
    STAILQ_FOREACH(record, LHBucketForHeader(header), bucket) {
        if (record->header != header) continue;
        needed += sizeof(char *) + record->pathSize;
        if (paths && needed <= capacity) {
            end -= record->pathSize;
            paths[matches] = (char *)paths + end;
            memcpy(paths[matches], record->path, record->pathSize);
        }
        matches++;
        if (firstOnly) break;
    }
    *count = matches;
    return needed;
}

// 打开镜像时仅需首条路径。缓冲区不够时在锁外分配，重新加锁后按最新清单复制。
static char **LHCopyHeaderPaths(const void *header, size_t *count, char **firstPath, size_t capacity) {
    char **paths = firstPath;
    for (;;) {
        size_t matches;
        pthread_mutex_lock(&imageLock);
        size_t needed = LHCollectHeaderPaths(header, paths, capacity, &matches, firstPath != NULL);
        pthread_mutex_unlock(&imageLock);
        if (needed && needed <= capacity) {
            if (count) *count = matches;
            return paths;
        }
        if (paths != firstPath) free(paths);
        if (!needed) return NULL;
        paths = malloc(needed);
        if (!paths) return NULL;
        capacity = needed;
    }
}

// 对外返回独立的堆快照，调用者可统一用 free 释放。
char **LHCopyImagePaths(const void *header, size_t *count) {
    if (!count) return NULL;
    *count = 0;
    return header ? LHCopyHeaderPaths(header, count, NULL, 0) : LHCopyAllPaths(count);
}

// 裸 header 只作匹配；重新打开路径并核对身份后才读取镜像内存。
struct libhooker_image *LHOpenImageForHeader(const void *header) {
    if (!header) return NULL;
    char *local[1 + PATH_MAX / sizeof(char *)];
    char **paths = LHCopyHeaderPaths(header, NULL, local, sizeof(local));
    if (!paths) return NULL;
    struct libhooker_image *image = LHOpenLoadedImage(paths[0]);
    if (paths != local) free(paths);
    if (image && image->imageHeader != header) { LHCloseImage(image); image = NULL; }
    return image;
}
