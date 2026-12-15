// 只保存已加载镜像的路径，查询时持有独立副本并在锁外取得 dyld 引用。
#include "dyldSyms.h"
#include <dlfcn.h>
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

// 调用者持锁，全量直接读取汇总值，按地址只遍历同桶记录。
static size_t LHImagePathsSize(const void *header, size_t *count) {
    if (!header) {
        *count = imageCount;
        return imageBytes;
    }
    size_t size = 0;
    *count = 0;
    struct LHImageRecord *record;
    STAILQ_FOREACH(record, LHBucketForHeader(header), bucket) {
        if (record->header != header) continue;
        size += sizeof(char *) + record->pathSize;
        (*count)++;
    }
    return size;
}

// 每次查询重新复制路径；锁外分配并重查空间，避免与 dyld/分配器形成锁循环。
char **LHCopyImagePaths(const void *header, size_t *count) {
    if (!count) return NULL;
    *count = 0;
    for (;;) {
        size_t currentCount = 0;
        pthread_mutex_lock(&imageLock);
        size_t capacity = LHImagePathsSize(header, &currentCount);
        pthread_mutex_unlock(&imageLock);
        if (!capacity) return NULL;
        char **paths = malloc(capacity);
        if (!paths) return NULL;
        pthread_mutex_lock(&imageLock);
        size_t needed = LHImagePathsSize(header, &currentCount);
        if (!needed || needed > capacity) {
            pthread_mutex_unlock(&imageLock);
            free(paths);
            if (!needed) return NULL;
            continue;
        }
        char *nextPath = (char *)(paths + currentCount);
        size_t index = 0;
        struct LHImageRecord *first = header ? STAILQ_FIRST(LHBucketForHeader(header)) : TAILQ_FIRST(&imageRecords);
        for (struct LHImageRecord *record = first; record;
             record = header ? STAILQ_NEXT(record, bucket) : TAILQ_NEXT(record, order)) {
            if (header && record->header != header) continue;
            paths[index++] = nextPath;
            memcpy(nextPath, record->path, record->pathSize);
            nextPath += record->pathSize;
        }
        pthread_mutex_unlock(&imageLock);
        *count = index;
        return paths;
    }
}

// 裸 header 只作匹配；重新打开路径并核对身份后才读取镜像内存。
struct libhooker_image *LHOpenImageForHeader(const void *header) {
    if (!header) return NULL;
    size_t count = 0;
    char **paths = LHCopyImagePaths(header, &count);
    struct libhooker_image *image = count ? LHOpenLoadedImage(paths[0]) : NULL;
    free(paths);
    if (image && image->imageHeader != header) { LHCloseImage(image); image = NULL; }
    return image;
}
