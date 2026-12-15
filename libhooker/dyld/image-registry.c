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
    pthread_mutex_unlock(&imageLock);
}

// 按加载顺序移除记录，释放内存不占用本地锁。
static void LHImageRemoved(const struct mach_header *header, intptr_t slide) {
    (void)slide;
    struct LHImageBucket *bucket = LHBucketForHeader(header);
    struct LHImageRecord *removed, *previous = NULL;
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
    }
    pthread_mutex_unlock(&imageLock);
    free(removed);
}

// 构造阶段注册，避免首次查询的初始化锁与并发 dyld 构造函数互相等待。
__attribute__((constructor)) static void LHInitializeImageRegistry(void) {
    _dyld_register_func_for_remove_image(LHImageRemoved);
    _dyld_register_func_for_add_image(LHImageAdded);
}

// 调用者持锁。全量快照的大小已知，空间足够时直接按加载顺序复制。
static size_t LHCollectAllPaths(char **paths, size_t capacity, size_t *count) {
    *count = imageCount;
    if (!paths || imageBytes > capacity) return imageBytes;
    char *next = (char *)(paths + imageCount);
    struct LHImageRecord *record;
    size_t i = 0;
    TAILQ_FOREACH(record, &imageRecords, order) {
        paths[i++] = next;
        memcpy(next, record->path, record->pathSize);
        next += record->pathSize;
    }
    return imageBytes;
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
static char **LHCopyPaths(const void *header, size_t *count, char **firstPath, size_t capacity) {
    char **paths = firstPath;
    for (;;) {
        size_t matches;
        pthread_mutex_lock(&imageLock);
        size_t needed = header ? LHCollectHeaderPaths(header, paths, capacity, &matches, firstPath != NULL)
                               : LHCollectAllPaths(paths, capacity, &matches);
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
    return LHCopyPaths(header, count, NULL, 0);
}

// 裸 header 只作匹配；重新打开路径并核对身份后才读取镜像内存。
struct libhooker_image *LHOpenImageForHeader(const void *header) {
    if (!header) return NULL;
    char *local[1 + PATH_MAX / sizeof(char *)];
    char **paths = LHCopyPaths(header, NULL, local, sizeof(local));
    if (!paths) return NULL;
    struct libhooker_image *image = LHOpenLoadedImage(paths[0]);
    if (paths != local) free(paths);
    if (image && image->imageHeader != header) { LHCloseImage(image); image = NULL; }
    return image;
}
