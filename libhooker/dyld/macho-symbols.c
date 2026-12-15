// 有界 Mach-O 解析与符号表查询；不负责镜像加载或磁盘缓存映射。
#include "macho-symbols.h"
#include <mach-o/loader.h>
#include <ptrauth.h>
#include <stdlib.h>
#include <string.h>

// 遍历经过边界检查的 Mach-O 加载命令。
static const struct load_command *LHCommand(const struct mach_header_64 *header, const uint8_t *cursor) {
    const uint8_t *begin = (const uint8_t *)(header + 1);
    if (cursor < begin || ((uintptr_t)cursor & 7) ||
        !LHRange(cursor - begin, 1, sizeof(struct load_command), header->sizeofcmds)) return NULL;
    const struct load_command *command = (const void *)cursor;
    if (command->cmdsize < sizeof(*command) || (command->cmdsize & 7) ||
        !LHRange(cursor - begin, command->cmdsize, 1, header->sizeofcmds)) return NULL;
    return command;
}

// 从 __TEXT 计算 slide，不依赖 dyld 的 C++ 对象布局。
uintptr_t LHImageSlide(const void *image) {
    const struct mach_header_64 *header = image;
    if (!header || header->magic != MH_MAGIC_64) return UINTPTR_MAX;
    const uint8_t *cursor = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *command = LHCommand(header, cursor);
        if (!command) return UINTPTR_MAX;
        if (command->cmd == LC_SEGMENT_64 && command->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *segment = (const void *)command;
            if (!strncmp(segment->segname, "__TEXT", 16)) return (uintptr_t)header - segment->vmaddr;
        }
        cursor += command->cmdsize;
    }
    return UINTPTR_MAX;
}

// 仅为指令段中的符号添加 PAC，保留数据符号的原始地址。
static void *LHSignSymbol(const void *image, uint64_t value, uintptr_t slide) {
    const struct mach_header_64 *header = image;
    const uint8_t *cursor = (const void *)(header + 1);
    void *pointer = (void *)(value + slide);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *command = LHCommand(header, cursor);
        if (!command) break;
        if (command->cmd == LC_SEGMENT_64 && command->cmdsize >= sizeof(struct segment_command_64)) {
            const struct segment_command_64 *segment = (const void *)command;
            if (LHRange(sizeof(*segment), segment->nsects, sizeof(struct section_64), command->cmdsize)) {
                const struct section_64 *sections = (const void *)(segment + 1);
                for (uint32_t j = 0; j < segment->nsects; j++) {
                    if (value >= sections[j].addr && value - sections[j].addr < sections[j].size &&
                        (sections[j].flags & (S_ATTR_PURE_INSTRUCTIONS | S_ATTR_SOME_INSTRUCTIONS))) {
                        return ptrauth_sign_unauthenticated(pointer, ptrauth_key_function_pointer, 0);
                    }
                }
            }
        }
        cursor += command->cmdsize;
    }
    return pointer;
}

// 只为未命中请求分配节点，slot 保留原结果下标；链中下标加一，零表示链尾。
struct LHNameIndex {
    uint32_t head, filter;
    uint32_t next, slot;
    size_t bytes;
};

// 按块混合指定范围的字节，允许不对齐的字符串。
static uint32_t LHNameHash(const char *name, size_t length) {
    const uint64_t prime = UINT64_C(0x9e3779b97f4a7c15);
    uint64_t hash = length;
    if (length < 8) {
        for (size_t i = 0; i < length; i++) hash = (hash ^ (unsigned char)name[i]) * prime;
    } else {
        // 尾块允许与前块重叠，始终在名字范围内读取。
        uint64_t tail;
        memcpy(&tail, name + length - 8, 8);
        while (length > 8) {
            uint64_t word;
            memcpy(&word, name, 8);
            hash = (hash ^ word) * prime;
            name += 8;
            length -= 8;
        }
        hash = (hash ^ tail) * prime;
    }
    return ((hash ^ (hash >> 33)) * prime) >> 32;
}

// 乘积高位选桶，低五位在桶内标记候选，避免大多数未命中遍历链表。
static struct LHNameIndex *LHNameBucket(struct LHNameIndex *index, uint32_t capacity,
                                        const char *name, size_t bytes, uint32_t *bit) {
    uint32_t hash = LHNameHash(name, bytes);
    *bit = 1u << (hash & 31);
    return &index[((uint64_t)hash * capacity) >> 32];
}

// 返回桶内标记的数量，用于判断前缀能否区分请求。
static uint32_t LHFillBuckets(struct LHNameIndex *index, uint32_t count, const char **names, size_t prefix) {
    uint32_t occupied = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct LHNameIndex *node = &index[i];
        uint32_t bit;
        struct LHNameIndex *bucket = LHNameBucket(index, count, names[node->slot],
                                                  prefix ? prefix : node->bytes, &bit);
        if (!(bucket->filter & bit)) occupied++;
        bucket->filter |= bit;
        node->next = bucket->head;
        bucket->head = i + 1;
    }
    return occupied;
}

// 前缀最多读取三个 64 位块，过短或过于集中时改用完整名字。
static size_t LHIndexNames(struct LHNameIndex *index, const char **names, void **results, size_t wanted) {
    uint32_t count = 0;
    size_t prefix = 3 * sizeof(uint64_t);
    for (size_t i = 0; i < wanted; i++) {
        if (!names[i] || results[i]) continue;
        size_t bytes = strlen(names[i]) + 1;
        if (bytes < prefix) prefix = bytes;
        index[count].slot = (uint32_t)i;
        index[count].bytes = bytes;
        count++;
    }
    if (prefix >= sizeof(uint64_t)) {
        if (LHFillBuckets(index, count, names, prefix) > count / 2) return prefix;
        for (uint32_t i = 0; i < count; i++) index[i].head = index[i].filter = 0;
    }
    LHFillBuckets(index, count, names, 0);
    return 0;
}

// 磁盘符号区可能未对齐，先复制固定项，再检查类型和字符串偏移。
static const char *LHReadName(const struct nlist_64 *symbols, size_t i, struct nlist_64 *symbol,
                              const char *strings, size_t stringSize) {
    memcpy(symbol, (const uint8_t *)symbols + i * sizeof(*symbol), sizeof(*symbol));
    if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_SECT || !symbol->n_value) return NULL;
    uint32_t offset = symbol->n_un.n_strx;
    return offset && offset < stringSize ? strings + offset : NULL;
}

// 小表或索引分配失败时直接匹配，仍需验证字符串表内的终止符。
static void LHSearchLinear(const void *image, uintptr_t slide, const struct nlist_64 *symbols,
                           size_t count, const char *strings, size_t stringSize,
                           const char **names, void **results, size_t wanted, size_t remaining) {
    for (size_t i = 0; i < count; i++) {
        struct nlist_64 symbol;
        const char *name = LHReadName(symbols, i, &symbol, strings, stringSize);
        if (!name || !memchr(name, 0, stringSize - symbol.n_un.n_strx)) continue;
        for (size_t j = 0; j < wanted; j++) {
            if (results[j] || !names[j] || strcmp(name, names[j])) continue;
            results[j] = LHSignSymbol(image, symbol.n_value, slide);
            if (!--remaining) return;
        }
    }
}

// 只对散列匹配的候选逐字节核对，包含末尾零，按文件顺序保留首个匹配。
static void LHSearchBatch(const void *image, uintptr_t slide, const struct nlist_64 *symbols,
                          size_t count, const char *strings, size_t stringSize,
                          const char **names, void **results, size_t wanted, size_t remaining) {
    struct LHNameIndex local[8], *index = NULL;
    if (count >= 16 && wanted <= UINT32_MAX && remaining <= SIZE_MAX / sizeof(*index)) {
        if (remaining <= sizeof(local) / sizeof(*local)) {
            index = local;
            memset(index, 0, remaining * sizeof(*index));
        } else {
            index = calloc(remaining, sizeof(*index));
        }
    }
    if (!index) {
        LHSearchLinear(image, slide, symbols, count, strings, stringSize, names, results, wanted, remaining);
        return;
    }
    const uint32_t capacity = (uint32_t)remaining;
    size_t prefix = LHIndexNames(index, names, results, wanted);
    for (size_t i = 0; i < count; i++) {
        struct nlist_64 symbol;
        const char *name = LHReadName(symbols, i, &symbol, strings, stringSize);
        if (!name) continue;
        size_t available = stringSize - symbol.n_un.n_strx;
        size_t bytes = prefix;
        if (bytes > available) continue;
        if (!bytes) {
            const char *end = memchr(name, 0, available);
            if (!end) continue;
            bytes = (size_t)(end - name) + 1;
        }
        uint32_t bit;
        struct LHNameIndex *bucket = LHNameBucket(index, capacity, name, bytes, &bit);
        if (!(bucket->filter & bit)) continue;
        uint32_t *link = &bucket->head;
        while (*link) {
            struct LHNameIndex *node = &index[*link - 1];
            if (node->bytes > available || memcmp(name, names[node->slot], node->bytes)) {
                link = &node->next;
                continue;
            }
            results[node->slot] = LHSignSymbol(image, symbol.n_value, slide);
            *link = node->next;
            remaining--;
        }
        if (!remaining) break;
    }
    if (index != local) free(index);
}

// 单查的比较长度固定，先核对首尾，允许两段重叠且不越过终止符。
static bool LHNameMatches(const char *name, const char *single, size_t bytes) {
    if (bytes < 4) return !memcmp(name, single, bytes);
    if (bytes < 8) return !memcmp(name, single, 4) && !memcmp(name + bytes - 4, single + bytes - 4, 4);
    if (memcmp(name + bytes - 8, single + bytes - 8, 8)) return false;
    if (bytes == 8) return true;
    if (memcmp(name, single, 8)) return false;
    return bytes <= 16 || !memcmp(name + 8, single + 8, bytes - 16);
}

// 在有长度限制的 nlist 与字符串表中查找符号。
void LHSearchTable(const void *image, uintptr_t slide, const struct nlist_64 *symbols,
                   size_t count, const char *strings, size_t stringSize,
                   const char **names, void **results, size_t wanted) {
    if (!count || !stringSize) return;
    size_t remaining = 0, last = 0;
    for (size_t i = 0; i < wanted; i++) {
        if (results[i] || !names[i]) continue;
        remaining++;
        last = i;
    }
    if (!remaining) return;
    if (remaining > 1) {
        LHSearchBatch(image, slide, symbols, count, strings, stringSize, names, results, wanted, remaining);
        return;
    }
    const char *single = names[last];
    size_t bytes = strlen(single) + 1;
    for (size_t i = 0; i < count; i++) {
        struct nlist_64 symbol;
        const char *name = LHReadName(symbols, i, &symbol, strings, stringSize);
        if (name && bytes <= stringSize - symbol.n_un.n_strx && LHNameMatches(name, single, bytes)) {
            results[last] = LHSignSymbol(image, symbol.n_value, slide);
            return;
        }
    }
}

// 在内存 Mach-O 中查找普通符号，补充导出表和本地缓存查询。
void LHSearchImage(const void *image, uintptr_t slide, const char **names, void **results, size_t count) {
    if (LHAllSymbolsFound(results, count)) return;
    const struct mach_header_64 *header = image;
    if (!header || header->magic != MH_MAGIC_64) return;
    const struct symtab_command *symtab = NULL;
    const struct segment_command_64 *linkedit = NULL;
    const uint8_t *cursor = (const void *)(header + 1);
    for (uint32_t i = 0; i < header->ncmds; i++) {
        const struct load_command *command = LHCommand(header, cursor);
        if (!command) return;
        if (command->cmd == LC_SYMTAB && command->cmdsize >= sizeof(*symtab)) symtab = (const void *)command;
        if (command->cmd == LC_SEGMENT_64 && command->cmdsize >= sizeof(*linkedit)) {
            const struct segment_command_64 *segment = (const void *)command;
            if (!strncmp(segment->segname, "__LINKEDIT", 16)) linkedit = segment;
        }
        cursor += command->cmdsize;
    }
    if (!symtab || !linkedit || symtab->symoff < linkedit->fileoff || symtab->stroff < linkedit->fileoff ||
        !LHRange(symtab->symoff - linkedit->fileoff, symtab->nsyms, sizeof(struct nlist_64), linkedit->filesize) ||
        !LHRange(symtab->stroff - linkedit->fileoff, symtab->strsize, 1, linkedit->filesize)) return;
    uintptr_t base = slide + linkedit->vmaddr - linkedit->fileoff;
    LHSearchTable(image, slide, (const void *)(base + symtab->symoff), symtab->nsyms,
                  (const char *)(base + symtab->stroff), symtab->strsize, names, results, count);
}
