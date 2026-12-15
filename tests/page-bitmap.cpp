// 用普通字节数组穷举位图边界与分区，不访问真实镜像或代码页。
#include "../libhooker/mem/page-bitmap.h"
#include <cassert>
#include <cstdio>
#include <cstring>

// 逐位参考值用于核对跨组、首尾掩码以及范围内的空洞。
static void testRanges() {
    uint8_t bits[16] = {};
    LHBitmapRange range = {};
    range.include(0, 0);
    assert(!range.intersects(bits, 0, 128));
    for (size_t n = 0; n < 128; n++) {
        size_t bit = (n * 73 + 59) % 128;
        bits[bit / 8] |= 1u << (bit % 8);
        range.include(bit, 1);
        for (size_t start = 0; start < 128; start++) {
            bool expected = false;
            assert(!range.intersects(bits, start, 0));
            for (size_t end = start; end < 128; end++) {
                expected |= (bits[end / 8] & (1u << (end % 8))) != 0;
                assert(range.intersects(bits, start, end - start + 1) == expected);
            }
        }
    }
}

// 穷举一个字节的两种输入，确认借用、独立存储以及空集合三种情况。
static void testPartition() {
    for (unsigned x = 0; x < 256; x++) {
        for (unsigned y = 0; y < 256; y++) {
            const uint8_t bits = x, selection = y;
            uint8_t storage[2] = {};
            const uint8_t *inside = nullptr, *outside = nullptr;
            auto split = LHBitmapSplit::classify(&bits, &selection, {0, 1});
            bool mixed = (x & y) && (x & ~y);
            assert(split.extraBytes(2048) == (mixed ? 4096 : 0));
            split.partition(&bits, &selection, 1, mixed ? storage : nullptr, inside, outside);
            assert((inside ? *inside : 0u) == (x & y));
            assert((outside ? *outside : 0u) == (x & ~y));
            if (!mixed) {
                assert(!inside || inside == &bits);
                assert(!outside || outside == &bits);
            }
        }
    }
}

// 以 16 KiB 页核对首尾相隔较远的非空分区。
int main() {
    testRanges();
    testPartition();
    constexpr size_t width = 16384 / 8;
    uint8_t bits[width] = {}, selection[width] = {}, storage[2 * width];
    bits[0] = 1;
    bits[width - 1] = 128;
    selection[0] = 1;
    memset(storage, 0xff, sizeof(storage));
    auto split = LHBitmapSplit::classify(bits, selection, {0, width});
    const uint8_t *inside = nullptr, *outside = nullptr;
    split.partition(bits, selection, width, storage, inside, outside);
    assert(inside && outside && !memcmp(inside, selection, width));
    for (size_t i = 0; i < width; i++) assert((inside[i] | outside[i]) == bits[i]);
    puts("page-bitmap: range boundaries, shared storage and 65536 partitions passed");
}
