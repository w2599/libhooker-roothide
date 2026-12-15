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

// 桶头和同桶下一项都存请求下标加一，零表示链尾。
struct LHNameIndex {
    uint32_t heads[4];
    uint32_t next;
    uint32_t hash;
};

// 按块混合整个名字，兼顾长公共前缀和不对齐的字符串。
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

// 每项提供四个桶，高两位选桶，减少不命中时需要访问的链节点。
static uint32_t *LHNameBucket(struct LHNameIndex *index, size_t wanted, uint32_t hash) {
    return &index[hash % wanted].heads[hash >> 30];
}

// 只索引本轮尚未得到结果的请求，保留重名的每个位置。
static void LHIndexNames(struct LHNameIndex *index, const char **names, void **results, size_t wanted) {
    for (size_t i = 0; i < wanted; i++) {
        if (!names[i] || results[i]) continue;
        index[i].hash = LHNameHash(names[i], strlen(names[i]));
        uint32_t *head = LHNameBucket(index, wanted, index[i].hash);
        index[i].next = *head;
        *head = (uint32_t)(i + 1);
    }
}

// 磁盘符号区可能未对齐，先复制固定项，再检查类型和字符串偏移。
static const char *LHReadName(const struct nlist_64 *symbols, size_t i, struct nlist_64 *symbol,
                              const char *strings, size_t stringSize) {
    memcpy(symbol, (const uint8_t *)symbols + i * sizeof(*symbol), sizeof(*symbol));
    if ((symbol->n_type & N_STAB) || (symbol->n_type & N_TYPE) != N_SECT || !symbol->n_value) return NULL;
    uint32_t offset = symbol->n_un.n_strx;
    return offset && offset < stringSize ? strings + offset : NULL;
}

// 多个请求共享一次遍历，按文件顺序保留第一个匹配。
static void LHSearchBatch(const void *image, uintptr_t slide, const struct nlist_64 *symbols,
                          size_t count, const char *strings, size_t stringSize,
                          const char **names, void **results, size_t wanted, size_t remaining) {
    // 小批量使用栈空间，短表或分配失败时顺序匹配。
    struct LHNameIndex local[8], *index = NULL;
    if (count >= 16 && wanted <= UINT32_MAX && wanted <= SIZE_MAX / sizeof(*index)) {
        if (wanted <= sizeof(local) / sizeof(*local)) {
            index = local;
            memset(index, 0, wanted * sizeof(*index));
        } else {
            index = calloc(wanted, sizeof(*index));
        }
        if (index) LHIndexNames(index, names, results, wanted);
    }
    for (size_t i = 0; i < count; i++) {
        struct nlist_64 symbol;
        const char *name = LHReadName(symbols, i, &symbol, strings, stringSize);
        if (!name) continue;
        const char *end = memchr(name, 0, stringSize - symbol.n_un.n_strx);
        if (!end) continue;
        if (index) {
            uint32_t hash = LHNameHash(name, end - name);
            uint32_t *link = LHNameBucket(index, wanted, hash);
            while (*link) {
                uint32_t j = *link - 1;
                if (index[j].hash != hash || strcmp(name, names[j])) {
                    link = &index[j].next;
                    continue;
                }
                results[j] = LHSignSymbol(image, symbol.n_value, slide);
                *link = index[j].next;
                remaining--;
            }
        } else {
            for (size_t j = 0; j < wanted; j++) {
                if (results[j] || !names[j] || strcmp(name, names[j])) continue;
                results[j] = LHSignSymbol(image, symbol.n_value, slide);
                remaining--;
            }
        }
        if (!remaining) break;
    }
    if (index && index != local) free(index);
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
    // 只剩一个名字时连同末尾零一起比较，省去每行的终止符扫描。
    const char *single = names[last];
    size_t bytes = strlen(single) + 1;
    for (size_t i = 0; i < count; i++) {
        struct nlist_64 symbol;
        const char *name = LHReadName(symbols, i, &symbol, strings, stringSize);
        if (name && bytes <= stringSize - symbol.n_un.n_strx && !memcmp(name, single, bytes)) {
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
