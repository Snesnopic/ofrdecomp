// entropy decoders: ent=1 (fast, FUN_00004710) and ent=2 (slow, FUN_00109ab0).

#include "../../include/optimfrog_decoder.h"
#include <bit>
#include <cstring>

// ============================================================
// OFR_ModelContext  (mirrors binary's "segment tree" context)
// ============================================================
// Binary layout:
//   +0x00  long*   freqs array (allocated separately)
//   +0x08  uint    num_symbols
//   +0x0c  uint    total_freq   (running sum)
//   +0x10  uint    limit
//   +0x14  uint    num_nodes    (smallest power-of-two >= num_symbols)
// freqs[0..num_nodes-1]           = internal nodes (left-subtree sum only)
// freqs[num_nodes..+num_symbols-1] = leaf frequencies

void OFR_ModelContext::init(uint32_t symbols, uint32_t lim) {
    num_symbols = symbols;
    limit       = lim;
    num_nodes   = 1;
    while (num_nodes < num_symbols) num_nodes <<= 1;

    freqs.assign(num_nodes * 2, 0u);
    for (uint32_t i = 0; i < num_symbols; ++i)
        freqs[num_nodes + i] = 1u;
    total_freq = num_symbols;
    rebuild_tree(1);
}

// FUN_00105df0
void OFR_ModelContext::halve_freqs() {
    total_freq = 0;
    for (uint32_t i = 0; i < num_symbols; ++i) {
        uint32_t& f = freqs[num_nodes + i];
        f = ((f - 1u) >> 1) + 1u;
        total_freq += f;
    }
    rebuild_tree(1);
}

// FUN_00105bb0: internal[node] = sum of left-child subtree
uint32_t OFR_ModelContext::rebuild_tree(uint32_t node) {
    if (num_nodes <= node) return freqs[node];
    uint32_t left  = rebuild_tree(node * 2);
    uint32_t right = rebuild_tree(node * 2 + 1);
    freqs[node] = left;   // store only left-subtree sum
    return left + right;
}

// ============================================================

void OFR_EntropyDecoder::init(uint32_t depth, uint32_t ch, uint32_t entropy_type) {
    this->bit_depth = depth;
    this->channels = ch;
    this->type = entropy_type;
}

// FUN_00004220, once per block
void OFR_EntropyDecoder::init_from_bitstream(OFR_RangeCoder* rc) {
    uint32_t w = rc->read_12bit_value();
    weight  = (double)(w - 1) / (double)w;
    weight2 = 1.0 - weight;   // binary derives weight2 from weight (1-ULP off vs 1/w)
    needs_init = true;
}

static inline int32_t unzigzag(uint32_t v) { return (int32_t)((v & 1u) ? ~(v >> 1) : (v >> 1)); }

// ent=2 (FUN_00109ab0): quotient by a width that follows the mean magnitude, then the remainder
int32_t OFR_EntropyDecoder::decode_slow(double& var, OFR_RangeCoder* rc) {
    const uint32_t width = (((uint32_t)trunc_to_int64_cvttsd2si(var) >> 2) & 0x3fffffffu) + 1u;
    const bool wide = width >= 0x4001u;      // too wide for one uniform value: power of two and plain bits
    const uint32_t shift = wide ? (uint32_t)std::bit_width(width) - 1u : 0u;

    const uint32_t quotient = rc->decode_symbol(quotients);
    uint32_t value;
    if (quotient != 31u) {
        value = wide ? rc->read_uniform_bits(shift) + (quotient << shift) : rc->decode_uniform(width) + quotient * width;
    } else {
        // escape: the bit length from the largest quotient's one up, then the bits
        const uint32_t low = (uint32_t)std::bit_width(wide ? 31u << shift : width * 31u) - 1u;
        if (low >= bit_depth) throw OFR_StreamError("entropy escape exceeds the bit depth");
        const uint32_t bits = rc->decode_uniform(bit_depth - low) + low;
        value = rc->read_uniform_bits(bits) + (1u << (bits & 0x1fu));
    }

    // the reference converts a zero-extended 64-bit value (0x5e1d): never negative, never clamped
    var = var * weight + (double)value * weight2;
    return unzigzag(value);
}

// ent=1 (FUN_00005ef0): the context is the exponent of the variance
int32_t OFR_EntropyDecoder::decode_fast(double& var, OFR_RangeCoder* rc) {
    uint64_t vbits;
    std::memcpy(&vbits, &var, 8);
    const uint32_t idx = (uint32_t)((vbits >> 52) + 0xfffffc01u);   // unbiased exponent
    if (idx >= contexts.size()) throw OFR_StreamError("entropy variance out of range");

    uint32_t value = rc->decode_symbol(contexts[idx]);
    if (value >= 8u) {
        const uint32_t group = (value - 8u) >> 3;
        value = ((value & 7u) << group) + (1u << (group + 3u)) + rc->read_uniform_bits(group);
    }
    var = (double)value * (double)value * weight2 + weight2 + var * weight;
    return unzigzag(value);
}

void OFR_EntropyDecoder::decode_block(int32_t* dest, uint32_t count, OFR_RangeCoder* rc) {
    if (needs_init) {
        if (type == 1) {
            contexts.resize(bit_depth * 2u);
            for (OFR_SymbolTable& c : contexts) c.init(bit_depth < 4u ? 1u << bit_depth : bit_depth * 8u - 0x10u);
        } else {
            quotients.init(32u);
        }
        variance[0] = variance[1] = type == 1 ? 1.0 : 0.0;
        needs_init = false;
    }
    // interleaved channels share the contexts, not the variance
    const uint32_t mask = channels == 2 ? 1u : 0u;
    if (type == 1) for (uint32_t i = 0; i < count; ++i) dest[i] = decode_fast(variance[i & mask], rc);
    else           for (uint32_t i = 0; i < count; ++i) dest[i] = decode_slow(variance[i & mask], rc);
}
