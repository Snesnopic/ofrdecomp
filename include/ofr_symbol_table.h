// adaptive frequencies of up to 240 symbols, for the ent=1 and ent=2 coders. every symbol seen adds 2,
// and at 0x8000 in all (0x8001 when the total is odd) the frequencies are halved. the reference keeps a binary tree (FUN_00002bd0),
// here they are cumulative and searched 16 at a time: same numbers, same bitstream
#ifndef OFR_SYMBOL_TABLE_H
#define OFR_SYMBOL_TABLE_H

#include "ofr_simd.h"

class OFR_SymbolTable {
public:
    static constexpr uint32_t MAX_SYMBOLS = 240;
    struct Slot { uint32_t symbol, start, freq; };

    uint32_t total = 0;

    void init(uint32_t count) {
        symbols = count;
        uint32_t freq[MAX_SYMBOLS];
        std::fill(freq, freq + count, 1u);
        build(freq);
    }

    // the slot `position` (below total) falls in, which is then counted. halve() has to follow
    Slot take(uint32_t position) {
        uint32_t base = 0, block = 0, end = total;
        if (symbols > SMALL) {
            block = split_sorted<2>(blocks, position);
            base = unpack16(blocks[block]);                  // not above position: unchanged
            if ((block + 1u) * WIDTH < symbols) end = unpack16(blocks[block + 1u]) - 2u;
        }
        int16_t* t = inner + block * WIDTH;
        const uint32_t i = symbols > SMALL ? split_sorted<2>(t, position - base) : split_sorted<4>(t, position);
        const uint32_t start = base + unpack16(t[i]), symbol = block * WIDTH + i;
        const bool closes = symbol + 1u == symbols || (symbols > SMALL && i + 1u == WIDTH);
        if (!closes) end = base + unpack16(t[i + 1u]) - 2u;
        total += 2u;
        return {symbol, start, end - start};
    }

    // the same for a known symbol
    Slot take_symbol(uint32_t symbol) {
        uint32_t position = unpack16(inner[symbol]);
        if (symbols > SMALL) position += unpack16(blocks[symbol / WIDTH]);
        return take(position);
    }

    // apart from take(), because the range coder still needs the old total in between
    void halve() {
        if (total < 0x8000u) return;
        uint32_t freq[MAX_SYMBOLS];
        for (uint32_t i = 0; i < symbols; i++) {
            const uint32_t base = symbols > SMALL ? unpack16(blocks[i / WIDTH]) : 0u;
            uint32_t end = total;
            if (i + 1u < symbols) end = unpack16(inner[i + 1u]) + (symbols > SMALL ? unpack16(blocks[(i + 1u) / WIDTH]) : 0u);
            freq[i] = ((end - base - unpack16(inner[i]) - 1u) >> 1) + 1u;
        }
        build(freq);
    }

private:
    static constexpr uint32_t WIDTH = 16, SMALL = 32;   // up to SMALL symbols one level is enough

    void build(const uint32_t* freq) {
        std::fill(std::begin(blocks), std::end(blocks), (int16_t)0x7fff);
        std::fill(std::begin(inner), std::end(inner), (int16_t)0x7fff);
        total = 0;
        uint32_t base = 0;
        for (uint32_t i = 0; i < symbols; i++) {
            if (symbols > SMALL && i % WIDTH == 0) {
                base = total;
                blocks[i / WIDTH] = pack16(base);
            }
            inner[i] = pack16(total - base);
            total += freq[i];
        }
    }

    uint32_t symbols = 0;
    int16_t blocks[WIDTH];                  // frequencies before each block
    int16_t inner[MAX_SYMBOLS];             // frequencies before each symbol, from the start of its block
};

#endif
