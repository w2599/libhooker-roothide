#ifndef LH_PAGE_BITMAP_H
#define LH_PAGE_BITMAP_H
#include <stddef.h>
#include <stdint.h>

// 记下非空位图的字节范围，允许范围中存在空洞。
struct LHBitmapRange {
    size_t first, end;

    // 合并页内的非空位区间，转换为半开字节区间。
    void include(size_t offset, size_t size) {
        if (!size) return;
        size_t begin = offset / 8;
        size_t limit = (offset + size - 1) / 8 + 1;
        if (!end || begin < first) first = begin;
        if (limit > end) end = limit;
    }

    // 仅检查与已记录范围重叠的字节，首尾单独屏蔽区间外的位。
    bool intersects(const uint8_t *bits, size_t offset, size_t size) const {
        if (!size || !end) return false;
        size_t lastBit = offset + size - 1;
        size_t left = offset / 8, right = lastBit / 8;
        if (left >= end || right < first) return false;
        unsigned head = 0xffu << (offset % 8);
        unsigned tail = 0xffu >> (7 - lastBit % 8);
        if (left == right) return (bits[left] & head & tail) != 0;
        if ((bits[left] & head) || (bits[right] & tail)) return true;
        size_t stop = right < end ? right : end;
        for (size_t i = left + 1 > first ? left + 1 : first; i < stop; i++)
            if (bits[i]) return true;
        return false;
    }
};

// 两组数据均存在时才需要独立位图。单组数据沿用只读的原位图。
struct LHBitmapSplit {
    bool inside, outside;

    // 只需判断两侧是否非空，不需要计算各自的位数。
    static LHBitmapSplit classify(const uint8_t *bits, const uint8_t *selection, LHBitmapRange range) {
        uint8_t in = 0, out = 0;
        for (size_t i = range.first; i < range.end; i++) {
            in |= bits[i] & selection[i];
            out |= bits[i] & ~selection[i];
        }
        return {in != 0, out != 0};
    }

    // 计算两组独立位图需要的额外字节数。
    size_t extraBytes(size_t width) const {
        return inside && outside ? 2 * width : 0;
    }

    // 单组借用原表，混合分区写入调用者预留的连续空间。
    void partition(const uint8_t *bits, const uint8_t *selection, size_t width, uint8_t *storage,
                   const uint8_t *&included, const uint8_t *&excluded) const {
        if (!inside || !outside) {
            included = inside ? bits : nullptr;
            excluded = outside ? bits : nullptr;
            return;
        }
        included = storage;
        excluded = storage + width;
        for (size_t i = 0; i < width; i++) {
            storage[i] = bits[i] & selection[i];
            storage[i + width] = bits[i] & ~selection[i];
        }
    }
};

#endif
