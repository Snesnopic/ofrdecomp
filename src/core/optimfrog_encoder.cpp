// lossless encoder. reuses the decoder's predictors forward, and pairs them with the duals of the
// entropy decoders; all it adds is the range encoder and the container writer.
#include "../../include/optimfrog_decoder.h"
#include "../../include/optimfrog_encoder.h"
#include "../../include/optimfrog_tables.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <numeric>
#include <thread>
#include <vector>

static inline int floor_log2_u(uint32_t x) { return std::bit_width(x) - 1; }
static inline uint32_t zigzag(int32_t r) { return (r >= 0) ? ((uint32_t)r << 1) : (((0u - (uint32_t)r) << 1) - 1u); }

// ---- ent=1 (dual of OFR_EntropyDecoder::decode_fast) ----
struct FastEntropyEncoder {
    std::vector<OFR_SymbolTable> contexts;   // shared by the channels, as in the decoder
    double weight = 0, rest = 0;
    void init(uint32_t bit_depth, uint32_t w) {
        weight = (double)(w - 1) / (double)w;
        rest = 1.0 - weight;   // as in the decoder: for a w that isn't a power of two, 1/w differs
        contexts.resize(bit_depth * 2u);
        for (OFR_SymbolTable& c : contexts) c.init(bit_depth < 4u ? 1u << bit_depth : bit_depth * 8u - 0x10u);
    }
    void encode_sample(OFR_RangeEncoder& enc, double& var, int32_t residual) {
        const uint32_t value = zigzag(residual);
        uint64_t vbits;
        std::memcpy(&vbits, &var, 8);
        OFR_SymbolTable& c = contexts[(uint32_t)((vbits >> 52) + 0xfffffc01u)];
        if (value < 8u) {
            enc.encode_symbol(c, value);
        } else {
            const uint32_t group = (uint32_t)std::bit_width(value) - 4u;
            enc.encode_symbol(c, (group << 3) + (value >> group));
            enc.encode_bits(group, value & ((1u << group) - 1u));
        }
        var = (double)value * (double)value * rest + rest + var * weight;
    }
};

// ---- ent=2 (dual of OFR_EntropyDecoder::decode_slow) ----
struct SlowEntropyEncoder {
    OFR_SymbolTable quotients;
    double weight = 0, rest = 0;
    uint32_t bit_depth = 0;
    void init(uint32_t bd, uint32_t w) {
        weight = (double)(w - 1) / (double)w;
        rest = 1.0 - weight;
        bit_depth = bd;
        quotients.init(32u);
    }
    void encode_sample(OFR_RangeEncoder& enc, double& var, int32_t residual) {
        const uint32_t value = zigzag(residual);
        const uint32_t width = (((uint32_t)(int64_t)var >> 2) & 0x3fffffffu) + 1u;
        const bool wide = width >= 0x4001u;
        const uint32_t shift = wide ? (uint32_t)floor_log2_u(width) : 0u;
        const uint32_t quotient = wide ? value >> shift : value / width;
        if (quotient < 31u) {
            enc.encode_symbol(quotients, quotient);
            if (wide) enc.encode_bits(shift, value & ((1u << shift) - 1u));
            else enc.encode_uniform(width, value - quotient * width);
        } else {
            enc.encode_symbol(quotients, 31u);
            const int low = floor_log2_u(wide ? 31u << shift : width * 31u), high = floor_log2_u(value);
            enc.encode_uniform(bit_depth - (uint32_t)low, (uint32_t)(high - low));
            enc.encode_bits((uint32_t)high, value - (1u << high));
        }
        var = var * weight + (double)value * rest;
    }
};

// ---- ent=3 (acm) encoder (dual of OFR_EntropyAcm). all integer. ----
static uint32_t acm_mag_exp(int64_t mag) {
    uint32_t u17 = (uint32_t)((uint64_t)mag >> 16);
    uint32_t u19 = (uint32_t)((uint64_t)mag >> 32) & 0xffffu;
    if (u17 < 0x10000u) u19 = u17;
    uint32_t b = (u17 > 0xffffu) ? 16u : 0u;
    if (u19 > 0xffu) { u19 >>= 8; b |= 8u; }
    if (u19 > 0xfu)  { u19 >>= 4; b += 4u; }
    if (u19 > 3u)    { u19 >>= 2; b += 2u; }
    return (u19 > 1u ? 1u : 0u) + b;
}
static uint32_t acm_int_bitlen(uint32_t v) {
    uint32_t u19 = (v >> 16) ? (v >> 16) : v;
    uint32_t b = (v > 0xffffu) ? 16u : 0u;
    if (u19 > 0xffu) { u19 >>= 8; b |= 8u; }
    if (u19 > 0xfu)  { u19 >>= 4; b += 4u; }
    if (u19 > 3u)    { u19 >>= 2; b += 2u; }
    return (u19 > 1u ? 1u : 0u) + b;
}
struct AcmEncoder {
    // the settings the reference writes in every ent=3 block: one value context per magnitude
    // exponent, a history choice every RUN samples, buckets a quarter of the mean magnitude wide
    static constexpr uint32_t RUN_INDEX = 8, RUN = 1024, LIMIT_SHIFT = 16, K = 64, NSYM = 32;
    static constexpr int HISTORIES = 8;
    static constexpr uint8_t SILENT = 8;   // state for a run of zeros

    struct Chan {
        uint32_t state = 0, countdown = 0;
        size_t next_run = 0;
        int64_t hist[HISTORIES] = {};
        std::vector<OFR_ModelContext> state_ctx;
        std::vector<OFR_ModelContext> value_ctx;
        std::vector<uint8_t> plan;               // state of each run
    };
    std::vector<Chan> chans;
    uint32_t bit_depth = 0;

    static void advance(int64_t* hist, uint32_t value) {
        int64_t lv = (int64_t)value << 16;
        for (int i = 0; i < HISTORIES; ++i) hist[i] += (lv - hist[i]) >> (3 + i);
    }
    static int64_t magnitude(const int64_t* hist, uint32_t state) {
        return state != 0 ? std::max(hist[state], hist[state - 1]) : hist[0];
    }
    static uint32_t bucket_width(int64_t mag) { return (uint32_t)(((uint64_t)K * (uint64_t)mag) >> 24) + 1u; }

    // the histories don't depend on the state in use, so every state can be priced in one pass. the
    // first pass assumes geometric buckets, the following ones use what the previous plan coded
    static std::vector<uint8_t> plan_states(const int32_t* res, size_t count, size_t stride) {
        constexpr int PASSES = 3;
        std::vector<std::array<double, NSYM>> price(32), used(32);
        for (auto& row : price) for (uint32_t b = 0; b < NSYM; b++) row[b] = 2.18 + 0.36067 * b;
        std::vector<uint8_t> plan((count + RUN - 1) / RUN);

        for (int pass = 0; pass < PASSES; pass++) {
            for (auto& row : used) row.fill(0.25);
            int64_t hist[HISTORIES] = {};
            for (size_t run = 0; run < plan.size(); run++) {
                const size_t first = run * RUN, last = std::min<size_t>(count, first + RUN);
                bool silent = true;
                for (size_t i = first; i < last && silent; i++) silent = res[i * stride] == 0;
                if (silent) {
                    std::fill(std::begin(hist), std::end(hist), 0);
                    plan[run] = SILENT;
                    continue;
                }
                double cost[HISTORIES] = {};
                uint16_t cell[HISTORIES][RUN];
                for (size_t i = first; i < last; i++) {
                    const uint32_t value = zigzag(res[i * stride]);
                    for (uint32_t st = 0; st < HISTORIES; st++) {
                        const int64_t mag = magnitude(hist, st);
                        const uint32_t width = bucket_width(mag), e = acm_mag_exp(mag);
                        const uint32_t bucket = std::min(value / width, NSYM - 1u);
                        cost[st] += price[e][bucket] + std::log2((double)width);
                        cell[st][i - first] = (uint16_t)(e * NSYM + bucket);
                    }
                    advance(hist, value);
                }
                const size_t best = (size_t)(std::min_element(std::begin(cost), std::end(cost)) - std::begin(cost));
                plan[run] = (uint8_t)best;
                for (size_t i = 0; i < last - first; i++) used[cell[best][i] / NSYM][cell[best][i] % NSYM] += 1.0;
            }
            for (size_t e = 0; e < price.size(); e++) {
                double total = 0;
                for (double u : used[e]) total += u;
                for (uint32_t b = 0; b < NSYM; b++) price[e][b] = std::log2(total / used[e][b]) + (b == NSYM - 1u ? 3.0 : 0.0);
            }
        }
        return plan;
    }

    void init(OFR_RangeEncoder& enc, uint32_t bd, const std::vector<int32_t>& res, size_t ch) {
        bit_depth = bd;
        chans.assign(ch, Chan());
        for (size_t ci = 0; ci < ch; ++ci) {
            Chan& c = chans[ci];
            enc.encode_uniform(2, 1);                // the larger of two neighbouring histories
            enc.encode_uniform(16, RUN_INDEX);
            enc.encode_uniform(2, 1);                // one set of parameters for all the contexts
            enc.encode_uniform(2, 1);
            enc.encode_uniform(8, LIMIT_SHIFT - 12);
            enc.encode_bits(8, K - 1);
            enc.encode_uniform(128, NSYM - 2);
            for (uint32_t e = 0; e < bit_depth; ++e) enc.encode_uniform(2, 1);
            c.value_ctx.resize(bit_depth);
            for (OFR_ModelContext& v : c.value_ctx) v.init(NSYM, 1u << LIMIT_SHIFT);
            c.state_ctx.resize(9);
            for (OFR_ModelContext& v : c.state_ctx) v.init(9, 0x8000u);
            if (!res.empty()) c.plan = plan_states(res.data() + ci, res.size() / ch, ch);
        }
    }

    void encode_sample(OFR_RangeEncoder& enc, Chan& c, uint32_t value) {
        if (c.countdown == 0) {
            const uint32_t next = c.plan[c.next_run++];
            enc.encode_symbol(c.state_ctx[c.state], next);
            c.state = next;
            c.countdown = RUN;
            if (next == SILENT) std::fill(std::begin(c.hist), std::end(c.hist), 0);
        }
        c.countdown--;
        if (c.state == SILENT) return;

        const int64_t mag = magnitude(c.hist, c.state);
        OFR_ModelContext& ctx = c.value_ctx[acm_mag_exp(mag)];
        const uint32_t width = bucket_width(mag);
        const uint32_t bucket = value / width;
        if (bucket < NSYM - 1u) {
            enc.encode_symbol(ctx, bucket);
            uint32_t residual = value - bucket * width;
            if (width < 0x4001u) {
                enc.encode_uniform(width, residual);
            } else {
                uint32_t low = (width - 1u + 0x4000u) >> 14;
                uint32_t high = (width - 1u + low) / low;
                enc.encode_uniform(high, residual / low);
                enc.encode_uniform(low, residual % low);
            }
        } else {
            enc.encode_symbol(ctx, NSYM - 1u);       // escape
            uint32_t bits = acm_int_bitlen((NSYM - 1u) * width);
            uint32_t total_bits = acm_int_bitlen(value);
            enc.encode_uniform(bit_depth - bits, total_bits - bits);
            enc.encode_bits(total_bits, value - (1u << total_bits));
        }
        advance(c.hist, value);
    }
};

void ofr_put32(std::vector<uint8_t>& o, uint32_t v) {
    o.push_back((uint8_t)v); o.push_back((uint8_t)(v>>8)); o.push_back((uint8_t)(v>>16)); o.push_back((uint8_t)(v>>24));
}
static void put16(std::vector<uint8_t>& o, uint16_t v) { o.push_back((uint8_t)v); o.push_back((uint8_t)(v>>8)); }
static void put_tag(std::vector<uint8_t>& o, uint32_t tag) { ofr_put32(o, tag); }

// cascade sizes of the reference's presets 4 to 10. size2 counts the taps on the other channel
struct CascadeSize {
    int solve_shift;
    uint32_t window;
    std::vector<int> size1, size2;
};
static const CascadeSize CASCADES[OFR_CASCADE_COUNT] = {
    {5, 256, {8, 64, 32, 16},                    {8, 24, 16, 8}},
    {4, 256, {8, 96, 48, 24},                    {8, 32, 16, 8}},
    {3, 256, {8, 128, 64, 32},                   {8, 32, 16, 8}},
    {3, 256, {8, 192, 96, 48},                   {8, 64, 32, 16}},
    {2, 256, {8, 256, 128, 64},                  {8, 64, 32, 16}},
    {2, 256, {16, 512, 256, 128, 64},            {8, 128, 64, 32, 16}},
    {2, 256, {16, 896, 256, 128, 64},            {8, 128, 64, 32, 16}},
    {2, 512, {16, 896, 896, 256, 128, 64, 32, 16}, {8, 128, 128, 64, 32, 16, 8, 8}},
};
static constexpr uint32_t CASCADE_SOLVE_DELAY = 0x40;
static constexpr uint32_t CASCADE_DECAY = 992;   // in 1/1024
static const int CASCADE_TABLE1[8] = {512, 256, 128, 64, 128, 64, 32, 16};
static const int CASCADE_TABLE2[8] = {128, 64, 32, 16, 0, 0, 0, 0};

// steps in 1/1000: a tiny one for the short first stage, then the longest stage and the rest. a pair
// of longest stages splits its step into a slow and a fast one
static std::vector<int> cascade_steps(const CascadeSize& c, const OFR_EncodeParams& p) {
    std::vector<int> steps(c.size1.size(), (int)p.cascade_mu_rest);
    steps[0] = 1;
    steps[1] = (int)p.cascade_mu;
    if (c.size1[1] == c.size1[2]) {
        steps[1] = std::max((int)p.cascade_mu / 2, 1);
        steps[2] = std::min((int)p.cascade_mu * 2, 1023);
    }
    return steps;
}

static void write_cascade(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, bool stereo) {
    const CascadeSize& c = CASCADES[p.cascade];
    const std::vector<int> steps = cascade_steps(c, p);
    enc.encode_bits(3, (uint32_t)c.size1.size() - 1);
    enc.encode_bits(1, 1);
    enc.encode_bits(10, CASCADE_DECAY);
    enc.encode_bits(12, c.window - 2);
    enc.encode_bits(3, (uint32_t)c.solve_shift);
    enc.encode_bits(1, 0);                       // CASCADE_SOLVE_DELAY
    for (size_t s = 0; s < c.size1.size(); s++) {
        uint32_t index = 0;
        while (index < 8 && (CASCADE_TABLE1[index] != c.size1[s] || (stereo && CASCADE_TABLE2[index] != c.size2[s]))) index++;
        if (index < 8) {
            enc.encode_bits(5, index);
        } else {
            enc.encode_bits(5, 0x1f);
            enc.encode_bits(8, (uint32_t)c.size1[s] / 4 - 1);
            if (stereo) enc.encode_bits(8, (uint32_t)c.size2[s] / 4);
        }
        enc.encode_bits(10, (uint32_t)steps[s]);
    }
}

OFR_Block::OFR_Block(const int32_t* s, uint32_t n, int ch, int bits) : samples(s), frames(n), channels(ch), bps(bits) {
    const size_t count = (size_t)n * (size_t)ch, stride = (size_t)ch;
    for (int c = 0; c < channels && frames; c++) {
        const int32_t first = samples[c];
        uint32_t step = 0;
        raw_mn[c] = raw_mx[c] = first;
        for (size_t i = (size_t)c; i < count; i += stride) {
            const int32_t v = samples[i];
            raw_mn[c] = std::min(raw_mn[c], v);
            raw_mx[c] = std::max(raw_mx[c], v);
            if (step != 1) step = std::gcd(step, (uint32_t)std::abs((int64_t)v - first));
        }
        if (step > 1) {
            int64_t rest = (int64_t)first % step;
            if (rest > step / 2) rest -= step;
            if (rest < -(int64_t)(step / 2)) rest += step;
            mult[c] = step;
            offset[c] = (int)rest;
        }
        mn[c] = coded(c, raw_mn[c]);
        mx[c] = coded(c, raw_mx[c]);
    }
    if (mult[0] != 1 || mult[1] != 1) {
        scaled.resize(count);
        for (size_t i = 0; i < count; i++) scaled[i] = coded((int)(i % stride), samples[i]);
        samples = scaled.data();
    }
    data_bits = channels == 2 ? ofr_bitlen(std::min(mn[0], mn[1]), std::max(mx[0], mx[1])) : ofr_bitlen(mn[0], mx[0]);
    sh = (32 - data_bits) & 0x1f;
}

namespace {
using Block = OFR_Block;

struct Range { uint32_t first, count; };   // frames

// ---- post=2 value remap (dual of optimfrog_decoder_post2.cpp) ----
constexpr int64_t POST2_MAX_SPAN = (int64_t)1 << 24;   // full 24-bit range; keeps encoder + decoder memory bounded
constexpr int64_t POST2_DENSE_LIMIT = 131072;
constexpr double POST2_SCALE_Q = 4503599627370496.0;   // 2^52

struct Bitset {
    std::vector<uint64_t> w;
    size_t n = 0;
    void reset(size_t bits) { n = bits; w.assign((bits >> 6) + 1, 0); }
    bool get(size_t i) const { return ((w[i >> 6] >> (i & 63)) & 1u) != 0; }
    void set(size_t i) { w[i >> 6] |= (uint64_t)1u << (i & 63); }
    void clr(size_t i) { w[i >> 6] &= ~((uint64_t)1u << (i & 63)); }
};

struct RankTable {
    std::vector<uint32_t> prefix;
    void build(const Bitset& bs) {
        prefix.resize(bs.w.size() + 1);
        prefix[0] = 0;
        for (size_t i = 0; i < bs.w.size(); i++) prefix[i + 1] = prefix[i] + (uint32_t)std::popcount(bs.w[i]);
    }
    uint32_t rank_before(const Bitset& bs, size_t idx) const {
        const uint32_t bit = (uint32_t)(idx & 63);
        const uint64_t mask = bit ? (((uint64_t)1u << bit) - 1u) : 0u;
        return prefix[idx >> 6] + (uint32_t)std::popcount(bs.w[idx >> 6] & mask);
    }
};

static bool post2_is_cand(int tidx, double scale, int A, int B, int y) {
    const int64_t k0 = (int64_t)std::floor((double)y / scale);
    const int64_t lo = std::max<int64_t>(A, k0 - 1);
    const int64_t hi = std::min<int64_t>(B, k0 + 2);
    for (int64_t k = lo; k <= hi; k++) {
        if (ofr_remap_value(tidx, scale, (int)k) == y) return true;
    }
    return false;
}

static double post2_quantize_scale(double s, int64_t& qscale) {
    if (!(s > 1.002) || !(s <= 256.0)) { qscale = 0; return 1.0; }
    qscale = (int64_t)std::llround(s * POST2_SCALE_Q);
    const double exact = (double)qscale / POST2_SCALE_Q;
    if (!(exact > 1.0) || !(exact <= 256.0)) { qscale = 0; return 1.0; }
    return exact;
}

static void post2_write32(OFR_RangeEncoder& enc, uint32_t v) {
    enc.encode_uniform(256, v & 0xffu);
    enc.encode_uniform(256, (v >> 8) & 0xffu);
    enc.encode_uniform(256, (v >> 16) & 0xffu);
    enc.encode_uniform(256, (v >> 24) & 0xffu);
}

// exact dual of build_present in optimfrog_decoder_post2.cpp
static void post2_encode_present(OFR_RangeEncoder& enc, int A, int B, int tidx, double scale,
                                 const Bitset& actual, Bitset& present) {
    const size_t n = (size_t)((int64_t)B - A + 1);
    Bitset cand;
    cand.reset(n);
    const int64_t v_lo = std::max<int64_t>(A, (int64_t)std::floor(((double)A - 2.0) / scale));
    const int64_t v_hi = std::min<int64_t>(B, (int64_t)std::ceil(((double)B + 2.0) / scale));
    for (int64_t v = v_lo; v <= v_hi; v++) {
        const int c = ofr_remap_value(tidx, scale, (int)v);
        if (c >= A && c <= B) cand.set((size_t)((int64_t)c - A));
    }

    present.reset(n);
    OFR_ModelContext c0, c1, c2, c3;
    c0.init(2, 0x8000);
    c1.init(2, 0x8000);
    c2.init(2, 0x8000);
    c3.init(3, 0x8000);
    auto get_b = [A, B](const Bitset& bs, int64_t v) -> bool {
        return v >= A && v <= B && bs.get((size_t)(v - A));
    };

    for (int64_t v = A; v <= B; v++) {
        const size_t idx = (size_t)(v - A);
        const bool prev_p = get_b(present, v - 1);
        const bool next_c = get_b(cand, v + 1);
        if (cand.get(idx)) {
            present.set(idx);
            continue;
        }
        const bool cur_a = actual.get(idx);
        enc.encode_symbol(c0, cur_a ? 1u : 0u);
        if (!cur_a) continue;
        present.set(idx);
        if (prev_p || next_c) {
            if (!prev_p && next_c) {
                if (!get_b(actual, v + 1)) {
                    enc.encode_symbol(c1, 0u);
                    present.clr(idx + 1);
                    v++;
                } else {
                    enc.encode_symbol(c1, 1u);
                }
            } else if (prev_p && !next_c) {
                if (!get_b(actual, v - 1)) {
                    enc.encode_symbol(c2, 0u);
                    present.clr(idx - 1);
                } else {
                    enc.encode_symbol(c2, 1u);
                }
            } else {
                if (!get_b(actual, v - 1)) {
                    enc.encode_symbol(c3, 0u);
                    present.clr(idx - 1);
                } else if (!get_b(actual, v + 1)) {
                    enc.encode_symbol(c3, 1u);
                    present.clr(idx + 1);
                    v++;
                } else {
                    enc.encode_symbol(c3, 2u);
                }
            }
        }
    }
}

static void post2_bounds_offsets(int tidx, bool neg, double& lo_off, double& hi_off) {
    // k*scale in [y + lo_off, y + hi_off]
    static constexpr double EPS = 0.9999999999;
    switch (tidx) {
        case 0: lo_off = 0.0;  hi_off = EPS;  break;
        case 1: lo_off = -EPS; hi_off = 0.0;  break;
        case 2: if (!neg) { lo_off = 0.0; hi_off = EPS; } else { lo_off = -EPS; hi_off = 0.0; } break;
        case 3: if (!neg) { lo_off = -EPS; hi_off = 0.0; } else { lo_off = 0.0; hi_off = EPS; } break;
        default: lo_off = -0.5; hi_off = 0.5; break;
    }
}

// effective density ratio around 0 (mirrors ofr 0x1000061c0)
static double post2_density_ratio(int A, int B, uint32_t frames, const Bitset& present, const std::vector<uint32_t>& hist) {
    const int lim = std::min(-A, B);
    if (lim <= 0) {
        size_t cnt = 0;
        for (size_t i = 0; i < present.w.size(); i++) cnt += (size_t)std::popcount(present.w[i]);
        const double span = (double)((int64_t)B - A + 1);
        return cnt > 0 ? std::max(1.0, span / (double)cnt) : 1.0;
    }
    const size_t z = (size_t)(-A);
    const uint32_t nz = frames > hist[z] ? frames - hist[z] : 0;
    const uint32_t target = (uint32_t)((double)nz * 0.5);
    uint32_t mass = 0, cnt = 0;
    int k = 0;
    for (; k < lim && mass < target; k++) {
        cnt += (present.get(z + 1 + (size_t)k) ? 1u : 0u) + (present.get(z - 1 - (size_t)k) ? 1u : 0u);
        mass += hist[z + 1 + (size_t)k] + hist[z - 1 - (size_t)k];
    }
    if (cnt == 0) return 1.0;
    const double r = (double)(2 * k) / (double)cnt;
    return r >= 1.002 ? r : 1.0;
}

// dense scale interval estimator (mirrors ofr 0x100006370, extended to negative side too)
static bool post2_interval_estimate(int A, int B, const Bitset& bm, int tidx, double& out_lo, double& out_hi) {
    double lo = 1.0, hi = 256.0;
    bool any = false;
    auto walk_side = [&](bool neg) {
        double lo_off = 0.0, hi_off = 0.0;
        post2_bounds_offsets(tidx, neg, lo_off, hi_off);
        const int limit = neg ? -A : B;
        if (limit <= 0) return;
        int k = 0, last_good = 0;
        for (int m = 1; m <= limit; m++) {
            const int64_t v = neg ? -(int64_t)m : (int64_t)m;
            if (!bm.get((size_t)(v - A))) continue;
            k++;
            const double num_lo = neg ? -((double)v + hi_off) : ((double)v + lo_off);
            const double num_hi = neg ? -((double)v + lo_off) : ((double)v + hi_off);
            const double nlo = std::max(lo, num_lo / (double)k);
            const double nhi = std::min(hi, num_hi / (double)k);
            if (nlo <= nhi) {
                lo = nlo; hi = nhi;
                last_good = k;
                any = true;
            } else {
                const double klo = std::ceil(num_lo / hi);
                const double khi = std::floor(num_hi / lo);
                if (klo == khi && klo > (double)last_good && klo <= (double)limit) {
                    const int kj = (int)klo;
                    const double jlo = std::max(lo, num_lo / (double)kj);
                    const double jhi = std::min(hi, num_hi / (double)kj);
                    if (jlo <= jhi) {
                        lo = jlo; hi = jhi;
                        k = last_good = kj;
                        any = true;
                    }
                }
            }
        }
    };
    if (B >= -A) { walk_side(false); walk_side(true); }
    else { walk_side(true); walk_side(false); }
    out_lo = lo;
    out_hi = hi;
    return any && hi >= 1.002 && lo <= hi;
}

struct Post2Cand {
    int tidx = 0;
    int64_t qscale = 0;
    double scale = 1.0;
    double score = 0.0;
};

static double post2_estimate_sparse_savings(int A, int B, uint32_t frames, int tidx, double scale,
                                            const std::vector<int32_t>& uniq, size_t& out_hits) {
    size_t hits = 0;
    for (int32_t y : uniq) {
        if (post2_is_cand(tidx, scale, A, B, y)) hits++;
    }
    out_hits = hits;
    if (uniq.empty() || hits == 0) return -1e9;
    const double span = (double)((int64_t)B - A + 1);
    const double misses = (double)(uniq.size() - hits);
    const double non_cand = std::max(1.0, span * (1.0 - 1.0 / scale));
    // adaptive c0 (limit=32768) spends ~1/(24576*ln2) bits per 0 when p1=0
    double c0_bits = non_cand / (24576.0 * 0.6931471805599453);
    if (misses > 0.0) {
        const double p1 = std::min(0.999999, misses / non_cand);
        const double h = -(p1 * std::log2(p1) + (1.0 - p1) * std::log2(1.0 - p1));
        c0_bits = std::max(c0_bits, non_cand * h + 2.0 * misses);
    }
    const double hdr_bytes = 12.0 + c0_bits / 8.0;
    const double eff_ratio = std::max(1.0, span / (span / scale + misses));
    return (double)frames * std::log2(eff_ratio) / 8.0 - hdr_bytes;
}

static void post2_refine_from_guess(int A, int B, uint32_t frames, const std::vector<int32_t>& by_abs,
                                    double g_est, std::vector<Post2Cand>& out) {
    if (!(g_est >= 1.002) || !(g_est <= 256.0)) return;
    for (int tidx = 0; tidx < 6; tidx++) {
        double lo = 1.0, hi = 256.0, g_cur = g_est;
        size_t inliers = 0;
        for (int32_t y : by_abs) {
            if (y == 0) continue;
            double lo_off = 0.0, hi_off = 0.0;
            post2_bounds_offsets(tidx, y < 0, lo_off, hi_off);
            const double mid_off = 0.5 * (lo_off + hi_off);
            const int64_t k = (int64_t)std::llround(((double)y + mid_off) / g_cur);
            if (k == 0) continue;
            double lb, ub;
            if (k > 0) { lb = ((double)y + lo_off) / (double)k; ub = ((double)y + hi_off) / (double)k; }
            else { lb = ((double)y + hi_off) / (double)k; ub = ((double)y + lo_off) / (double)k; }
            const double nlo = std::max(lo, lb), nhi = std::min(hi, ub);
            if (nlo <= nhi) {
                lo = nlo; hi = nhi;
                inliers++;
                if (inliers >= 4 && (inliers & (inliers - 1)) == 0) g_cur = 0.5 * (lo + hi);
            }
        }
        if (inliers * 2 <= by_abs.size() || lo > hi) continue;
        const double mid = 0.5 * (lo + hi);
        const double tries[4] = {g_est, mid, lo, hi};
        for (double s : tries) {
            int64_t qs = 0;
            const double ex = post2_quantize_scale(s, qs);
            if (qs == 0) continue;
            size_t hits = 0;
            const double sc = post2_estimate_sparse_savings(A, B, frames, tidx, ex, by_abs, hits);
            if (hits * 2 > by_abs.size() && sc > -64.0) out.push_back({tidx, qs, ex, sc});
        }
    }
}

static void post2_fft_radix2(std::vector<double>& re, std::vector<double>& im) {
    const size_t n = re.size();
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    constexpr double TWO_PI = 6.283185307179586476925286766559;
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = -TWO_PI / (double)len;
        const double wlen_r = std::cos(ang), wlen_i = std::sin(ang);
        const size_t half = len >> 1;
        for (size_t i = 0; i < n; i += len) {
            double wr = 1.0, wi = 0.0;
            for (size_t k = 0; k < half; k++) {
                const double ur = re[i + k], ui = im[i + k];
                const double vr = re[i + k + half] * wr - im[i + k + half] * wi;
                const double vi = re[i + k + half] * wi + im[i + k + half] * wr;
                re[i + k] = ur + vr; im[i + k] = ui + vi;
                re[i + k + half] = ur - vr; im[i + k + half] = ui - vi;
                const double nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

static void post2_sparse_search(int A, int B, uint32_t frames, const std::vector<int32_t>& uniq,
                                std::vector<Post2Cand>& out) {
    std::vector<int32_t> pos;
    pos.reserve(uniq.size());
    for (int32_t y : uniq) if (y > 0) pos.push_back(y);
    if (pos.size() < 30) {
        pos.clear();
        for (auto it = uniq.rbegin(); it != uniq.rend(); ++it) if (*it < 0) pos.push_back(-*it);
    }
    if (pos.size() < 30) return;

    std::vector<int32_t> by_abs = uniq;
    std::sort(by_abs.begin(), by_abs.end(), [](int32_t a, int32_t b) { return std::abs((int64_t)a) < std::abs((int64_t)b); });

    // values on a step also fit its submultiples, and integers can't tell a frequency from its mirror
    // image, so a match may be far below the real step: climb to the largest multiple that still fits
    auto refine_multiple = [&](double g_est) {
        const size_t stride = std::max<size_t>(1, pos.size() / 2000);
        for (double base : {g_est, g_est / (g_est - 1.0)}) {
            for (int k = (int)(256.0 / base); k >= 2 && base * (double)k >= 3.0; k--) {
                const double g = base * (double)k;
                size_t seen = 0, fits = 0;
                for (size_t i = 0; i < pos.size(); i += stride, seen++) {
                    const double q = (double)pos[i] / g;
                    if (std::abs(q - std::nearbyint(q)) * g <= 1.0) fits++;
                }
                if (fits * 20 < seen * 19) continue;
                post2_refine_from_guess(A, B, frames, by_abs, g, out);
                return;
            }
        }
    };

    // modular residue depletion detector: catches rational gains p/q even at small gains like 1.1
    {
        const size_t stride = std::max<size_t>(1, pos.size() / 4000);
        std::vector<int32_t> sub;
        sub.reserve(std::min<size_t>(pos.size(), 4000));
        for (size_t i = 0; i < pos.size(); i += stride) sub.push_back(pos[i]);
        const size_t n = sub.size();
        const int max_p = std::min(128, (int)(n / 20));
        struct ModHit { double strength; int p; int q; };
        std::vector<ModHit> hits;
        std::vector<uint32_t> cnt;
        for (int p = 2; p <= max_p; p++) {
            cnt.assign((size_t)p, 0);
            for (int32_t y : sub) cnt[(size_t)(y % p)]++;
            const double exp = (double)n / (double)p;
            const double thresh = std::min(exp * 0.4, exp - 5.0 * std::sqrt(exp));
            int empty = 0;
            double chi = 0.0;
            for (uint32_t c : cnt) {
                if ((double)c <= thresh) empty++;
                const double d = (double)c - exp;
                chi += d * d;
            }
            if (empty > 0 && empty < p) {
                // divide by p^(3/2) so primitive periods (e.g. 11, 23) rank ahead of their multiples (121, 115)
                const double strength = chi / (exp * (double)p * std::sqrt((double)p));
                const int q1 = p - empty;
                // estimate effective q from populated bins so banker's-rounding half-bins (e.g. 2.3 mod 23) give exact p/q
                std::vector<uint32_t> nz;
                nz.reserve((size_t)(p - empty));
                for (uint32_t c : cnt) if ((double)c > thresh) nz.push_back(c);
                std::sort(nz.begin(), nz.end());
                const size_t lo_i = nz.size() / 2;
                double hi_sum = 0.0;
                for (size_t i = lo_i; i < nz.size(); i++) hi_sum += (double)nz[i];
                const double hi_mean = hi_sum / (double)std::max<size_t>(1, nz.size() - lo_i);
                const int q2 = std::clamp((int)std::llround((double)n / hi_mean), 1, p - 1);
                for (int q : {q1, q2}) {
                    const int g = std::gcd(p, q);
                    const double ratio = (double)p / (double)q;
                    if (ratio >= 1.002 && ratio <= 256.0) hits.push_back({strength, p / g, q / g});
                }
            }
        }
        std::sort(hits.begin(), hits.end(), [](const ModHit& a, const ModHit& b) { return a.strength > b.strength; });
        std::vector<std::pair<int, int>> seen;
        for (const ModHit& h : hits) {
            if (seen.size() >= 6) break;
            if (std::find(seen.begin(), seen.end(), std::make_pair(h.p, h.q)) != seen.end()) continue;
            seen.push_back({h.p, h.q});
            post2_refine_from_guess(A, B, frames, by_abs, (double)h.p / (double)h.q, out);
        }
        // skip the FFT when a rational gain already matches almost every value
        Post2Cand best;
        for (const Post2Cand& c : out) if (c.score > best.score) best = c;
        if (best.score > 32.0) {
            size_t best_hits = 0;
            post2_estimate_sparse_savings(A, B, frames, best.tidx, best.scale, uniq, best_hits);
            if (best_hits * 20 >= uniq.size() * 19) {
                refine_multiple(best.scale);
                return;
            }
        }
    }

    // FFT on small positive-side differences + multi-scale zoom: catches arbitrary real/irrational gains
    constexpr int W = 4096;
    std::vector<double> re(2 * W, 0.0), im(2 * W, 0.0);
    uint64_t tot = 0;
    for (size_t step = 1; step <= 12; step++) {
        for (size_t i = step; i < pos.size(); i++) {
            const int64_t d = (int64_t)pos[i] - (int64_t)pos[i - step];
            if (d > 0 && d < W) { re[(size_t)d] += 1.0; tot++; }
        }
    }
    if (tot < 30) return;
    const double mean = (double)tot / (double)(W - 1);
    for (int d = 1; d < W; d++) re[(size_t)d] -= mean;
    post2_fft_radix2(re, im);

    std::vector<double> mags(W + 1, 0.0);
    for (int b = 0; b <= W; b++) mags[(size_t)b] = std::hypot(re[(size_t)b], im[(size_t)b]) / (double)tot;
    const double thresh = std::max(0.035, 4.2 / std::sqrt((double)tot));
    std::vector<std::pair<double, double>> peaks;
    for (int b = 4; b < W; b++) {
        if (mags[(size_t)b] > mags[(size_t)(b - 1)] && mags[(size_t)b] >= mags[(size_t)(b + 1)] && mags[(size_t)b] > thresh)
            peaks.push_back({mags[(size_t)b], (double)b / (2.0 * (double)W)});
    }
    if (mags[W] > thresh && mags[W] >= mags[W - 1]) peaks.push_back({mags[W], 0.5});
    std::sort(peaks.begin(), peaks.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    if (peaks.size() > 4) peaks.resize(4);

    constexpr double TWO_PI = 6.283185307179586476925286766559;
    const int64_t max_v = pos.back();
    std::vector<int32_t> sub;
    for (const auto& pk : peaks) {
        double f = pk.second;
        double half_w = 1.0 / (double)W;
        int64_t R = W;
        for (;;) {
            sub.clear();
            for (int32_t y : pos) { if (y <= R) sub.push_back(y); else break; }
            if (sub.size() < 80) {
                sub.clear();
                static constexpr size_t steps[] = {1, 2, 3, 4, 6, 8, 12, 16};
                for (size_t step : steps) {
                    for (size_t i = step; i < pos.size(); i++) {
                        const int64_t d = (int64_t)pos[i] - (int64_t)pos[i - step];
                        if (d > 0 && d <= R) sub.push_back((int32_t)d);
                    }
                    if (sub.size() >= 600) break;
                }
            }
            if (sub.size() > 600) {
                const size_t st = std::max<size_t>(1, sub.size() / 600);
                size_t w = 0;
                for (size_t i = 0; i < sub.size(); i += st) sub[w++] = sub[i];
                sub.resize(w);
            }
            if (sub.empty()) break;
            double best_f = f, best_m = -1.0;
            for (int j = -16; j <= 16; j++) {
                const double fj = f + half_w * ((double)j / 16.0);
                if (fj <= 0.0 || fj >= 0.5001) continue;
                double sr = 0.0, si = 0.0;
                for (int32_t y : sub) {
                    const double ang = TWO_PI * (double)y * fj;
                    sr += std::cos(ang);
                    si += std::sin(ang);
                }
                const double m = std::hypot(sr, si);
                if (m > best_m) { best_m = m; best_f = fj; }
            }
            f = best_f;
            if (R >= max_v) break;
            half_w = 0.25 / (double)R;
            R = std::min(max_v, (int64_t)((double)R * 2.5) + 1);
        }
        sub.clear();
        const size_t st = std::max<size_t>(1, pos.size() / 600);
        for (size_t i = 0; i < pos.size(); i += st) sub.push_back(pos[i]);
        for (int iter = 0; iter < 3; iter++) {
            double best_f = f, best_m = -1.0;
            for (int j = -12; j <= 12; j++) {
                const double fj = f + half_w * ((double)j / 12.0);
                if (fj <= 0.0 || fj >= 0.5001) continue;
                double sr = 0.0, si = 0.0;
                for (int32_t y : sub) {
                    const double ang = TWO_PI * (double)y * fj;
                    sr += std::cos(ang);
                    si += std::sin(ang);
                }
                const double m = std::hypot(sr, si);
                if (m > best_m) { best_m = m; best_f = fj; }
            }
            f = best_f;
            half_w /= 6.0;
        }
        if (f > 0.0) refine_multiple(1.0 / f);
        for (double fc : {f, 1.0 - f}) {
            if (fc >= 1.0 / 256.0 && fc <= 1.0 / 1.002) post2_refine_from_guess(A, B, frames, by_abs, 1.0 / fc, out);
        }
    }
}

struct Post2ChannelPlan {
    bool use = false;
    bool dense = false;
    bool has_gaps = false;
    int tidx = 0;
    int64_t qscale = 0;
    double scale = 1.0;
    double est_savings = 0.0;
    Bitset actual;
    std::vector<uint32_t> hist;
    std::vector<int32_t> uniq;
};

static double post2_eval_dense_cand(int A, int B, uint32_t frames, const Bitset& actual, const std::vector<uint32_t>& hist,
                                    int tidx, double scale) {
    OFR_RangeEncoder tmp;
    Bitset present;
    post2_encode_present(tmp, A, B, tidx, scale, actual, present);
    tmp.flush();
    const double eff = post2_density_ratio(A, B, frames, present, hist);
    const double hdr_bytes = (double)tmp.out.size() + 10.0;
    return (double)frames * std::log2(eff) / 8.0 - hdr_bytes;
}

static void post2_analyze_channel(const int32_t* raw, uint32_t frames, int channels, int ch,
                                  int A, int B, Post2ChannelPlan& plan) {
    if (A > 0 || B < 0 || B <= A) return;
    const int64_t span = (int64_t)B - A + 1;
    const size_t stride = (size_t)channels;
    const size_t total = (size_t)frames * stride;

    if (span <= POST2_DENSE_LIMIT) {
        plan.dense = true;
        plan.actual.reset((size_t)span);
        plan.hist.assign((size_t)span, 0);
        size_t distinct = 0;
        for (size_t i = (size_t)ch; i < total; i += stride) {
            const size_t idx = (size_t)((int64_t)raw[i] - A);
            if (plan.hist[idx]++ == 0) { plan.actual.set(idx); distinct++; }
        }
        // cheap early-out: no unused values between min and max
        if ((int64_t)distinct == span) return;
        plan.has_gaps = true;

        // build denoised bitmap to survive isolated rare extra values (mirrors ofr 0x100006280)
        Bitset denoised;
        denoised.reset((size_t)span);
        for (size_t i = 0; i < (size_t)span; i++) {
            const uint32_t prev_h = i > 0 ? plan.hist[i - 1] : 0;
            const uint32_t next_h = i + 1 < (size_t)span ? plan.hist[i + 1] : 0;
            uint32_t ref = 0;
            if (prev_h > 0 && next_h > 0) ref = std::min(prev_h, next_h);
            else ref = std::max(prev_h, next_h);
            const bool keep = ref >= 40 ? (plan.hist[i] >= (uint32_t)((double)ref * 0.25)) : (plan.hist[i] != 0);
            if (keep) denoised.set(i);
        }

        std::vector<std::pair<int, int64_t>> seen;
        auto try_scale = [&](int tidx, double s) {
            int64_t qs = 0;
            const double ex = post2_quantize_scale(s, qs);
            if (qs == 0) return;
            const auto key = std::make_pair(tidx, qs);
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) return;
            seen.push_back(key);
            const double sav = post2_eval_dense_cand(A, B, frames, plan.actual, plan.hist, tidx, ex);
            if (!plan.use || sav > plan.est_savings) {
                plan.use = true;
                plan.tidx = tidx;
                plan.qscale = qs;
                plan.scale = ex;
                plan.est_savings = sav;
            }
        };

        auto test_interval = [&](int tidx, double lo, double hi) {
            const double mid = 0.5 * (lo + hi);
            try_scale(tidx, lo);
            try_scale(tidx, lo + 1e-10);
            try_scale(tidx, mid);
            try_scale(tidx, hi - 1e-10);
            try_scale(tidx, hi);
            const double r = std::floor(mid + 0.5);
            if (std::abs(mid - r) < 0.001) try_scale(tidx, r);
        };

        for (int tidx = 0; tidx < 6; tidx++) {
            double lo = 1.0, hi = 256.0;
            if (post2_interval_estimate(A, B, plan.actual, tidx, lo, hi)) test_interval(tidx, lo, hi);
            if (post2_interval_estimate(A, B, denoised, tidx, lo, hi)) test_interval(tidx, lo, hi);
        }

        // sparse estimator recovers exact gain when dense consecutive-k walk sees gaps or early outliers
        const double raw_ratio = post2_density_ratio(A, B, frames, plan.actual, plan.hist);
        bool need_sparse = !plan.use || plan.est_savings <= 0.0 || plan.scale < 1.0 + 0.5 * (raw_ratio - 1.0);
        if (!need_sparse) {
            size_t hits = 0;
            for (int64_t v = A; v <= B; v++) {
                if (plan.actual.get((size_t)(v - A)) && post2_is_cand(plan.tidx, plan.scale, A, B, (int)v)) hits++;
            }
            if (hits * 100 < distinct * 99) need_sparse = true;
        }
        if (need_sparse) {
            plan.uniq.reserve(distinct);
            for (int64_t v = A; v <= B; v++) if (plan.actual.get((size_t)(v - A))) plan.uniq.push_back((int32_t)v);
            std::vector<Post2Cand> scands;
            post2_sparse_search(A, B, frames, plan.uniq, scands);
            std::sort(scands.begin(), scands.end(), [](const Post2Cand& a, const Post2Cand& b) { return a.score > b.score; });
            for (size_t i = 0; i < std::min<size_t>(scands.size(), 8); i++) try_scale(scands[i].tidx, scands[i].scale);
        }

        // very-small-alphabet tonal fallback (e.g. short-period pure tones with <= 512 distinct values)
        if ((!plan.use || plan.est_savings <= 0.0) && distinct <= 512 && (double)span >= (double)std::max<size_t>(distinct, 1) * 2.0) {
            const double coarse = std::min(256.0, std::max(2.0, (double)span / (double)std::max<size_t>(distinct, 1)));
            try_scale(0, coarse);
            try_scale(0, 256.0);
        }

        if (plan.use && plan.est_savings <= -32.0) plan.use = false;
        return;
    }

    // wide 24/32-bit range: subsample first so ungained audio costs <1ms and tiny RAM
    const uint32_t step = std::max<uint32_t>(1, frames / 16384);
    plan.uniq.reserve(std::min<uint32_t>(frames, 16384));
    for (uint32_t f = 0; f < frames; f += step) plan.uniq.push_back(raw[(size_t)f * stride + (size_t)ch]);
    std::sort(plan.uniq.begin(), plan.uniq.end());
    plan.uniq.erase(std::unique(plan.uniq.begin(), plan.uniq.end()), plan.uniq.end());
    if ((int64_t)plan.uniq.size() == span) return;
    plan.has_gaps = true;

    std::vector<Post2Cand> scands;
    post2_sparse_search(A, B, frames, plan.uniq, scands);
    if (scands.empty()) return;
    const auto best = std::max_element(scands.begin(), scands.end(),
                                       [](const Post2Cand& a, const Post2Cand& b) { return a.score < b.score; });
    if (best->score <= -32.0) return;

    plan.use = true;
    plan.tidx = best->tidx;
    plan.qscale = best->qscale;
    plan.scale = best->scale;
    plan.est_savings = best->score;
}

static bool try_build_post2_block(const int32_t* raw, const Block& src, Block& out) {
    if (src.frames == 0) return false;
    // decoder checks B - A < 2^28 and builds tables for every channel when any channel uses remap
    for (int c = 0; c < src.channels; c++) {
        if (src.raw_mn[c] <= INT32_MIN || src.raw_mx[c] >= INT32_MAX) return false;
        const int64_t span = (int64_t)src.raw_mx[c] - src.raw_mn[c] + 1;
        if (span <= 0 || span > POST2_MAX_SPAN) return false;
    }

    Post2ChannelPlan plans[2];
    for (int c = 0; c < src.channels; c++)
        post2_analyze_channel(raw, src.frames, src.channels, c, src.raw_mn[c], src.raw_mx[c], plans[c]);

    // cross-channel check on stereo: reuse the other channel's transform/scale when better
    if (src.channels == 2) {
        for (int c = 0; c < 2; c++) {
            const int other = 1 - c;
            if (!plans[other].use || !plans[c].has_gaps) continue;
            if (src.raw_mn[c] > 0 || src.raw_mx[c] < 0 || src.raw_mx[c] <= src.raw_mn[c]) continue;
            double sav = -1e9;
            if (plans[c].dense) {
                sav = post2_eval_dense_cand(src.raw_mn[c], src.raw_mx[c], src.frames, plans[c].actual, plans[c].hist,
                                            plans[other].tidx, plans[other].scale);
            } else {
                size_t hits = 0;
                sav = post2_estimate_sparse_savings(src.raw_mn[c], src.raw_mx[c], src.frames,
                                                    plans[other].tidx, plans[other].scale, plans[c].uniq, hits);
                if (hits * 2 <= plans[c].uniq.size()) sav = -1e9;
            }
            if (sav > -32.0 && (!plans[c].use || sav > plans[c].est_savings)) {
                plans[c].use = true;
                plans[c].tidx = plans[other].tidx;
                plans[c].qscale = plans[other].qscale;
                plans[c].scale = plans[other].scale;
                plans[c].est_savings = sav;
            }
        }
    }

    if (!plans[0].use && !(src.channels == 2 && plans[1].use)) return false;

    const size_t stride = (size_t)src.channels;
    const size_t count = (size_t)src.frames * stride;
    Bitset present[2];
    RankTable rank[2];
    OFR_RangeEncoder hdr;
    const uint32_t mask = (src.bps >= 32) ? 0xffffffffu : ((1u << src.bps) - 1u);

    bool any_shrunk = false;
    int out_mn[2] = {src.raw_mn[0], src.raw_mn[1]};
    int out_mx[2] = {src.raw_mx[0], src.raw_mx[1]};

    for (int c = 0; c < src.channels; c++) {
        hdr.encode_split((uint32_t)src.bps, (uint32_t)src.raw_mn[c] & mask);
        hdr.encode_split((uint32_t)src.bps, (uint32_t)src.raw_mx[c] & mask);
        hdr.encode_bits(1, plans[c].use ? 1u : 0u);
        if (!plans[c].use) continue;

        const int A = src.raw_mn[c], B = src.raw_mx[c];
        const size_t span = (size_t)((int64_t)B - A + 1);
        if (!plans[c].dense) {
            plans[c].actual.reset(span);
            for (size_t i = (size_t)c; i < count; i += stride) plans[c].actual.set((size_t)((int64_t)raw[i] - A));
        }

        hdr.encode_uniform(16, (uint32_t)plans[c].tidx);
        post2_write32(hdr, (uint32_t)(uint64_t)plans[c].qscale);
        post2_write32(hdr, (uint32_t)((uint64_t)plans[c].qscale >> 32));
        post2_encode_present(hdr, A, B, plans[c].tidx, plans[c].scale, plans[c].actual, present[c]);

        rank[c].build(present[c]);
        const size_t zero_idx = (size_t)(-(int64_t)A);
        out_mx[c] = (int)(rank[c].rank_before(present[c], span) - rank[c].rank_before(present[c], zero_idx + 1));
        out_mn[c] = -(int)rank[c].rank_before(present[c], zero_idx);
        if ((int64_t)out_mx[c] - out_mn[c] < (int64_t)B - A) any_shrunk = true;
    }
    if (!any_shrunk) return false;

    out.frames = src.frames;
    out.channels = src.channels;
    out.bps = src.bps;
    out.post_type = 2;
    out.scaled.resize(count);
    for (int c = 0; c < src.channels; c++) {
        out.raw_mn[c] = src.raw_mn[c];
        out.raw_mx[c] = src.raw_mx[c];
        out.mn[c] = out_mn[c];
        out.mx[c] = out_mx[c];
        if (!plans[c].use) {
            for (size_t i = (size_t)c; i < count; i += stride) out.scaled[i] = raw[i];
        } else {
            const int A = src.raw_mn[c];
            const size_t zero_idx = (size_t)(-(int64_t)A);
            const uint32_t rank_z = rank[c].rank_before(present[c], zero_idx);
            const uint32_t rank_z1 = rank[c].rank_before(present[c], zero_idx + 1);
            for (size_t i = (size_t)c; i < count; i += stride) {
                const int32_t v = raw[i];
                if (v == 0) {
                    out.scaled[i] = 0;
                } else if (v > 0) {
                    const size_t idx = (size_t)((int64_t)v - A);
                    out.scaled[i] = (int32_t)(rank[c].rank_before(present[c], idx + 1) - rank_z1);
                } else {
                    const size_t idx = (size_t)((int64_t)v - A);
                    out.scaled[i] = -(int32_t)(rank_z - rank[c].rank_before(present[c], idx));
                }
            }
        }
    }
    out.samples = out.scaled.data();
    out.data_bits = out.channels == 2 ? ofr_bitlen(std::min(out.mn[0], out.mn[1]), std::max(out.mx[0], out.mx[1]))
                                      : ofr_bitlen(out.mn[0], out.mx[0]);
    out.sh = (32 - out.data_bits) & 0x1f;
    out.post2_header = std::move(hdr);
    return true;
}
} // namespace

int ofr_lpc_max_order(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326220[p.stereo_order_idx] : p.mono_order;
}
int ofr_lpc_right_order(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326200[p.stereo_order_idx] : 0;
}
int ofr_lpc_interval(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326238[p.stereo_interval_idx] : p.mono_interval;
}

static std::vector<int32_t> lpc_residuals(const Block& b, const OFR_EncodeParams& p, Range range) {
    const double damping = (double)(p.pred_weight - 1) / (double)p.pred_weight;
    const int order = ofr_lpc_max_order(p, b.channels), interval = ofr_lpc_interval(p, b.channels);
    const int32_t* samples = b.samples + (size_t)range.first * (size_t)b.channels;
    std::vector<int32_t> res((size_t)range.count * (size_t)b.channels);
    if (b.channels == 1) {
        OFR_Predictor pd;
        pd.init(order, interval, damping);
        for (size_t i = 0; i < res.size(); i++) {
            const int v = samples[i];
            res[i] = b.residual(0, v, round_to_int32_cvtsd2si(pd.predict()));
            pd.update((double)v);
        }
        return res;
    }
    // the predictor state is far too large for a worker thread's stack
    auto pd = std::make_unique<OFR_PredictorStereo_Inner>();
    pd->init(damping, order, order - ofr_lpc_right_order(p, 2), (uint32_t)interval);
    for (size_t i = 0; i < res.size(); i += 2) {
        const int l = samples[i], r = samples[i + 1];
        res[i] = b.residual(0, l, round_to_int32_cvtsd2si(pd->predictLeft()));
        pd->updateLeft((double)l);
        res[i + 1] = b.residual(1, r, round_to_int32_cvtsd2si(pd->predictRight()));
        pd->updateRight((double)r);
    }
    return res;
}

static std::vector<int32_t> cascade_residuals(const Block& b, const OFR_EncodeParams& p, Range range) {
    const CascadeSize& c = CASCADES[p.cascade];
    const std::vector<int> steps = cascade_steps(c, p);
    std::vector<OFR_CascadeStage> stages(c.size1.size());
    for (size_t s = 0; s < stages.size(); s++)
        stages[s] = {c.size1[s], b.channels == 2 ? c.size2[s] : 0, (double)steps[s] / 1000.0};
    double eps = 1.0;
    for (int ch = 0; ch < b.channels; ch++)
        for (int v : {b.mn[ch], b.mx[ch]}) eps = std::max(eps, (double)std::abs((int64_t)v));

    const int32_t* samples = b.samples + (size_t)range.first * (size_t)b.channels;
    std::vector<int32_t> res((size_t)range.count * (size_t)b.channels);
    // too large for a worker thread's stack
    auto cascade = std::make_unique<OFR_Cascade>();
    cascade->init(b.channels, stages, eps, (double)CASCADE_DECAY / 1024.0, c.window, 1u << c.solve_shift, CASCADE_SOLVE_DELAY);
    for (size_t i = 0; i < res.size(); i++) {
        const int ch = b.channels == 2 ? (int)(i & 1) : 0;
        res[i] = b.residual(ch, samples[i], cascade->predict(ch));
        cascade->update(ch, (double)samples[i]);
    }
    return res;
}

static double square(int32_t v) { return (double)v * (double)v; }

// pred=3 names one of its two predictors per segment, the LPC's update interval being the segment
// length. both learn from every sample whichever is in use, so the choice can be made afterwards.
// returns the schedule and leaves the residuals of the chosen predictors in `res`
static std::vector<uint8_t> pick_predictors(std::vector<int32_t>& res, const std::vector<int32_t>& lpc, size_t channel,
                                            size_t channels, size_t first, size_t segment) {
    const size_t frames = res.size() / channels;
    std::vector<uint8_t> schedule;
    size_t begin = 0, end = std::min(first, frames);
    do {
        double cost_lpc = 0, cost_cascade = 0;
        for (size_t i = begin; i < end; i++) {
            cost_lpc += square(lpc[i * channels + channel]);
            cost_cascade += square(res[i * channels + channel]);
        }
        const bool cascade = cost_cascade <= cost_lpc;
        for (size_t i = begin; i < end && !cascade; i++) res[i * channels + channel] = lpc[i * channels + channel];
        schedule.push_back(cascade ? 1 : 0);
        begin = end;
        end = std::min(end + segment, frames);
    } while (begin < frames);
    return schedule;
}

static void write_schedules(OFR_RangeEncoder& enc, const std::vector<std::vector<uint8_t>>& schedules) {
    struct State { OFR_ModelContext ctx[2]; uint8_t prev = 0; };
    std::vector<State> state(schedules.size());
    for (State& s : state) for (OFR_ModelContext& c : s.ctx) c.init(2, 0x8000);
    for (size_t i = 0; i < schedules[0].size(); i++) {
        for (size_t c = 0; c < schedules.size(); c++) {
            enc.encode_symbol(state[c].ctx[state[c].prev], schedules[c][i]);
            state[c].prev = schedules[c][i];
        }
    }
}

void ofr_write_post1(OFR_RangeEncoder& enc, const OFR_Block& b) {
    const uint32_t mask = (b.bps >= 32) ? 0xffffffffu : ((1u << b.bps) - 1u);
    for (int c = 0; c < b.channels; c++) {
        const bool plain = b.mult[c] == 1 && b.offset[c] == 0;
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.raw_mn[c] & mask);
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.raw_mx[c] & mask);
        enc.encode_bits(1, plain ? 0 : 1);
        if (plain) continue;
        enc.encode_split((uint32_t)b.bps, b.mult[c] & mask);
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.offset[c] & mask);
    }
}

void ofr_write_lpc(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels) {
    enc.encode_bits(12, p.pred_weight - 2);
    if (channels == 2) {
        enc.encode_bits(3, (uint32_t)p.stereo_interval_idx);
        enc.encode_bits(5, (uint32_t)p.stereo_order_idx);
        return;
    }
    uint32_t iv = 0, od = 0;
    while (iv < 7 && DAT_00326238[iv] != p.mono_interval) iv++;
    enc.encode_bits(3, iv);
    if (iv == 7) enc.encode_bits(16, (uint32_t)(p.mono_interval - 1));
    while (od < 9 && DAT_00326220[od] != p.mono_order) od++;
    enc.encode_bits(5, od < 9 ? od : 31);
    if (od == 9) enc.encode_bits(8, (uint32_t)(p.mono_order - 1));
}

void ofr_encode_entropy(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels, int data_bits,
                        const std::vector<int32_t>& res) {
    const size_t count = res.size();
    if (p.ent == 3) {
        AcmEncoder acm;
        acm.init(enc, (uint32_t)data_bits, res, (size_t)channels);
        for (size_t i = 0; i < count; i++)
            acm.encode_sample(enc, acm.chans[channels == 2 ? (i & 1) : 0], zigzag(res[i]));
        return;
    }
    enc.encode_bits(12, p.ent_weight - 2);
    if (p.ent == 2) {
        SlowEntropyEncoder ent; ent.init((uint32_t)data_bits, p.ent_weight);
        double var[2] = {0.0, 0.0};   // slow path variance starts at 0.0
        for (size_t i = 0; i < count; i++) ent.encode_sample(enc, var[channels == 2 ? (i & 1) : 0], res[i]);
    } else {
        FastEntropyEncoder ent; ent.init((uint32_t)data_bits, p.ent_weight);   // contexts shared by the channels
        double var[2] = {1.0, 1.0};
        for (size_t i = 0; i < count; i++) ent.encode_sample(enc, var[channels == 2 ? (i & 1) : 0], res[i]);
    }
}

// the range alone tells how many bytes a stream takes, and a symbol's own frequency how it changes:
// pricing a set of parameters needs neither the cumulative frequencies nor the output
namespace {
struct SizeCounter {
    uint32_t range = 0x80000000u;
    uint64_t bytes = 0;

    void renorm() {
        const uint32_t shifts = (uint32_t)(std::countl_zero(range - 1u) - 1) >> 3;
        range <<= 8u * shifts;
        bytes += shifts;
    }
    void uniform(uint32_t max_val, uint32_t val) {
        const uint32_t step = range / max_val;
        range = val < max_val - 1u ? step : range - val * step;
        renorm();
    }
    void bits(uint32_t count, uint32_t value) {
        while (count > 0) {
            const uint32_t n = std::min(count, 12u), last = (1u << n) - 1u, v = value & last, step = range >> n;
            range = v < last ? step : range - v * step;
            renorm();
            value >>= n;
            count -= n;
        }
    }
};

struct SizeContext {
    static constexpr uint32_t MAX_SYMBOLS = 240;
    uint32_t total = 0, symbols = 0;
    uint16_t freq[MAX_SYMBOLS];

    void init(uint32_t count) {
        total = symbols = count;
        std::fill(freq, freq + count, (uint16_t)1);
    }
    void count(SizeCounter& c, uint32_t symbol) {
        const uint32_t f = freq[symbol], step = c.range / total;
        c.range = symbol + 1u < symbols ? step * f : c.range - (total - f) * step;
        c.renorm();
        freq[symbol] = (uint16_t)(f + 2u);
        total += 2u;
        if (total < 0x8000u) return;
        total = 0;
        for (uint32_t i = 0; i < symbols; i++) total += freq[i] = (uint16_t)(((freq[i] - 1u) >> 1) + 1u);
    }
};

// one candidate window of ent=1, see FastEntropyEncoder
struct FastSize {
    SizeCounter counter;
    std::vector<SizeContext> contexts;
    double weight = 0, rest = 0, var[2] = {1.0, 1.0};

    FastSize(uint32_t depth, uint32_t window) : contexts(depth * 2u) {
        weight = (double)(window - 1) / (double)window;
        rest = 1.0 - weight;
        for (SizeContext& c : contexts) c.init(depth < 4u ? 1u << depth : depth * 8u - 16u);
    }
    void add(size_t ch, uint32_t value) {
        uint64_t bits;
        std::memcpy(&bits, &var[ch], 8);
        SizeContext& c = contexts[(uint32_t)((bits >> 52) + 0xfffffc01u)];
        if (value < 8u) {
            c.count(counter, value);
        } else {
            const uint32_t group = (uint32_t)std::bit_width(value) - 4u;
            c.count(counter, (group << 3) + (value >> group));
            counter.bits(group, value);
        }
        var[ch] = (double)value * (double)value * rest + rest + var[ch] * weight;
    }
};

// one candidate window of ent=2, see SlowEntropyEncoder
struct SlowSize {
    SizeCounter counter;
    SizeContext context;
    uint32_t depth;
    double weight = 0, rest = 0, var[2] = {0.0, 0.0};

    SlowSize(uint32_t depth_, uint32_t window) : depth(depth_) {
        weight = (double)(window - 1) / (double)window;
        rest = 1.0 - weight;
        context.init(32);
    }
    void add(size_t ch, uint32_t value) {
        const uint32_t width = (((uint32_t)(int64_t)var[ch] >> 2) & 0x3fffffffu) + 1u;
        const bool wide = width >= 0x4001u;
        const uint32_t shift = wide ? (uint32_t)floor_log2_u(width) : 0u;
        const uint32_t symbol = wide ? value >> shift : value / width;
        if (symbol < 31u) {
            context.count(counter, symbol);
            if (wide) counter.bits(shift, value);
            else counter.uniform(width, value - symbol * width);
        } else {
            context.count(counter, 31u);
            const int low = floor_log2_u(wide ? 31u << shift : width * 31u), high = floor_log2_u(value);
            counter.uniform(depth - (uint32_t)low, (uint32_t)(high - low));
            counter.bits((uint32_t)high, value);
        }
        var[ch] = var[ch] * weight + (double)value * rest;
    }
};

// coded size for each window, all of them in one pass over the residuals
template <class Size, size_t N>
std::array<uint64_t, N> coded_sizes(const std::array<uint32_t, N>& windows, int channels, int data_bits,
                                    const std::vector<int32_t>& res) {
    std::vector<Size> sizes;
    for (uint32_t w : windows) sizes.emplace_back((uint32_t)data_bits, w);
    for (size_t i = 0; i < res.size(); i++) {
        const uint32_t value = zigzag(res[i]);
        for (Size& s : sizes) s.add(channels == 2 ? (i & 1) : 0, value);
    }
    std::array<uint64_t, N> out;
    for (size_t i = 0; i < N; i++) out[i] = sizes[i].counter.bytes;
    return out;
}
} // namespace

namespace {
struct Prediction {
    OFR_EncodeParams params;
    std::vector<int32_t> res;
    std::vector<std::vector<uint8_t>> schedules;   // pred=3 only, one per channel
};
} // namespace

static Prediction predict_block(const Block& b, const OFR_EncodeParams& p) {
    const Range all{0, b.frames};
    Prediction out{p, {}, {}};
    if (p.pred == 1) {
        out.res = lpc_residuals(b, p, all);
        return out;
    }
    out.res = cascade_residuals(b, p, all);
    if (p.pred == 3) {
        const std::vector<int32_t> lpc = lpc_residuals(b, p, all);
        const size_t first = (size_t)(ofr_lpc_max_order(p, b.channels) - ofr_lpc_right_order(p, b.channels) + 1);
        const size_t segment = (size_t)ofr_lpc_interval(p, b.channels);
        for (int c = 0; c < b.channels; c++)
            out.schedules.push_back(pick_predictors(out.res, lpc, (size_t)c, (size_t)b.channels, first, segment));
    }
    return out;
}

// rough coded size in bits: the values of a short window cost about the log of their mean magnitude.
// the first quarter is left out, the predictors are still converging there
static double estimate_bits(const std::vector<int32_t>& res, size_t channels) {
    constexpr size_t WINDOW = 256;
    const size_t frames = res.size() / channels;
    double bits = 0;
    for (size_t c = 0; c < channels; c++) {
        for (size_t begin = frames / 4; begin < frames; begin += WINDOW) {
            const size_t end = std::min(begin + WINDOW, frames);
            double sum = 0;
            for (size_t i = begin; i < end; i++) sum += std::abs((double)res[i * channels + c]);
            const double n = (double)(end - begin);
            bits += n * std::log2(sum / n + 0.4);
        }
    }
    return bits;
}

// doubles or halves the values in `fields` together for as long as the estimate improves
template <class Estimate>
static void fit(OFR_EncodeParams& p, std::initializer_list<uint32_t OFR_EncodeParams::*> fields, uint32_t lowest,
                uint32_t highest, double& best, const Estimate& estimate) {
    for (const bool up : {false, true}) {
        bool moved = false;
        for (;;) {
            OFR_EncodeParams next = p;
            bool valid = true;
            for (auto field : fields) {
                next.*field = up ? p.*field * 2 : p.*field / 2;
                valid = valid && next.*field >= lowest && next.*field <= highest;
            }
            if (!valid) break;
            const double bits = estimate(next);
            if (bits >= best) break;
            best = bits;
            p = next;
            moved = true;
        }
        if (moved) break;
    }
}

OFR_EncodeParams ofr_fit_predictors(const OFR_Block& b, OFR_EncodeParams p) {
    constexpr uint32_t EXCERPT = 1u << 17;
    const uint32_t count = std::min(b.frames, EXCERPT);
    const Range excerpt{(b.frames - count) / 2, count};
    const size_t channels = (size_t)b.channels;
    if (count == 0) return p;

    if (p.pred != 2) {
        auto estimate = [&](const OFR_EncodeParams& q) { return estimate_bits(lpc_residuals(b, q, excerpt), channels); };
        double best = estimate(p);
        fit(p, {&OFR_EncodeParams::pred_weight}, 128, 4096, best, estimate);
    }
    if (p.pred != 1) {
        auto estimate = [&](const OFR_EncodeParams& q) { return estimate_bits(cascade_residuals(b, q, excerpt), channels); };
        double best = estimate(p);
        fit(p, {&OFR_EncodeParams::cascade_mu, &OFR_EncodeParams::cascade_mu_rest}, 5, 1000, best, estimate);
        fit(p, {&OFR_EncodeParams::cascade_mu}, 5, 1000, best, estimate);
    }
    return p;
}

void ofr_fit_entropy(const OFR_Block& b, OFR_EncodeParams& params, const std::vector<int32_t>& res, bool any_coder) {
    OFR_EncodeParams best = params;
    uint64_t best_size = UINT64_MAX;
    auto consider = [&](int ent, uint32_t window, uint64_t size) {
        if (size >= best_size) return;
        best_size = size;
        best.ent = ent;
        best.ent_weight = window;
    };
    if (any_coder || params.ent == 3) {
        OFR_EncodeParams acm = params;
        acm.ent = 3;
        OFR_RangeEncoder enc;
        ofr_encode_entropy(enc, acm, b.channels, b.data_bits, res);
        consider(3, params.ent_weight, enc.out.size());
    }
    if (any_coder || params.ent != 3) {
        static constexpr std::array<uint32_t, 5> WINDOWS = {24, 32, 48, 64, 96};
        const auto fast = coded_sizes<FastSize>(WINDOWS, b.channels, b.data_bits, res);
        const auto slow = coded_sizes<SlowSize>(WINDOWS, b.channels, b.data_bits, res);
        for (size_t i = 0; i < WINDOWS.size(); i++) consider(1, WINDOWS[i], fast[i]);
        for (size_t i = 0; i < WINDOWS.size(); i++) consider(2, WINDOWS[i], slow[i]);
    }
    params = best;
}

std::vector<uint8_t> ofr_wrap_comp_block(uint32_t values, uint8_t sample_type, int channels, int post_type,
                                         int pred_type, int ent_type, const std::vector<uint8_t>& range_bytes) {
    uint16_t reserved = (uint16_t)(((uint16_t)ent_type << 11) | ((uint16_t)pred_type << 6) | (uint16_t)post_type);

    std::vector<uint8_t> payload;                       // D-4 bytes (everything after the CRC field)
    payload.reserve(range_bytes.size() + 16);
    ofr_put32(payload, values);
    payload.push_back(sample_type);
    payload.push_back((uint8_t)(channels - 1));
    payload.push_back((uint8_t)(reserved & 0xff)); payload.push_back((uint8_t)(reserved >> 8));
    payload.push_back(0x85);                            // encoder ID byte 0 (decoder skips it)
    payload.insert(payload.end(), range_bytes.begin(), range_bytes.end());   // range stream (out[0] = dummy b0)

    std::vector<uint8_t> comp;
    comp.reserve(payload.size() + 12);
    put_tag(comp, OFR_TAG_COMP);
    ofr_put32(comp, 4 + (uint32_t)payload.size());
    ofr_put32(comp, ofr_crc32(payload.data(), payload.size()));
    comp.insert(comp.end(), payload.begin(), payload.end());
    return comp;
}

static std::vector<uint8_t> write_block(const Block& b, uint8_t sample_type, const Prediction& prediction) {
    const OFR_EncodeParams& p = prediction.params;
    OFR_RangeEncoder enc;
    if (b.post_type == 2) enc = b.post2_header;
    else ofr_write_post1(enc, b);
    if (p.pred != 2) ofr_write_lpc(enc, p, b.channels);
    if (p.pred != 1) write_cascade(enc, p, b.channels == 2);
    if (p.pred == 3) write_schedules(enc, prediction.schedules);
    ofr_encode_entropy(enc, p, b.channels, b.data_bits, prediction.res);
    enc.flush();

    return ofr_wrap_comp_block(b.frames * (uint32_t)b.channels, sample_type, b.channels, b.post_type, p.pred, p.ent, enc.out);
}

// the predictors OFR_EncodeParams::search tries on each block. the plain LPC has less to describe
// and to learn, which pays off on very short or trivial blocks
static std::vector<OFR_EncodeParams> search_candidates(const OFR_EncodeParams& base) {
    OFR_EncodeParams full = base, small = base;
    full.pred = 3;
    full.cascade = OFR_CASCADE_COUNT - 1;
    full.stereo_order_idx = 4;
    full.mono_order = 64;
    small.pred = 1;
    small.stereo_order_idx = 0;
    small.mono_order = 12;
    return {full, small};
}

OFR_EncodedBlock ofr_encode_comp_block(const int32_t* samples, uint32_t frames, int channels, int bps,
                                       uint8_t sample_type, const OFR_EncodeParams& params) {
    const Block source(samples, frames, channels, bps);
    const bool tune = params.tune || params.search;
    const std::vector<OFR_EncodeParams> cands = params.search ? search_candidates(params) : std::vector<OFR_EncodeParams>{params};
    auto encode_best = [&](const Block& blk, std::vector<uint8_t>& best) {
        for (const OFR_EncodeParams& c : cands) {
            Prediction prediction = predict_block(blk, tune ? ofr_fit_predictors(blk, c) : c);
            if (tune) ofr_fit_entropy(blk, prediction.params, prediction.res, params.search);
            std::vector<uint8_t> comp = write_block(blk, sample_type, prediction);
            if (best.empty() || comp.size() < best.size()) best = std::move(comp);
        }
    };
    OFR_EncodedBlock block;
    encode_best(source, block.comp);
    if (params.remap && sample_type != OFR_SAMPLE_FLOAT32) {
        Block remapped;
        if (try_build_post2_block(samples, source, remapped)) encode_best(remapped, block.comp);
    }
    return block;
}

void ofr_assemble_file(bool is_float, uint64_t total_values, uint8_t sample_type, int channels, uint32_t samplerate,
                       const std::vector<OFR_EncodedBlock>& blocks, std::vector<uint8_t>& file,
                       const std::vector<uint8_t>& head, const std::vector<uint8_t>& tail) {
    size_t size = 64 + head.size() + tail.size();
    for (const OFR_EncodedBlock& b : blocks) size += b.comp.size() + b.deta.size();

    file.clear();
    file.reserve(size);
    put_tag(file, is_float ? OFR_TAG_OFRX : OFR_TAG_OFR);
    ofr_put32(file, 17);                                 // main block size
    ofr_put32(file, (uint32_t)total_values);
    put16(file, (uint16_t)(total_values >> 32));
    file.push_back(sample_type);
    file.push_back((uint8_t)(channels - 1));             // channel config
    ofr_put32(file, samplerate);
    put16(file, 0x2585);                                 // encoder ID (informational)
    file.push_back(0x02);                                // compression
    put16(file, 20);                                     // minDecoderVersion - 4500

    put_tag(file, OFR_TAG_HEAD);
    ofr_put32(file, (uint32_t)head.size());
    file.insert(file.end(), head.begin(), head.end());

    for (const OFR_EncodedBlock& b : blocks) {
        file.insert(file.end(), b.comp.begin(), b.comp.end());
        file.insert(file.end(), b.deta.begin(), b.deta.end());
    }

    put_tag(file, OFR_TAG_TAIL);
    ofr_put32(file, (uint32_t)tail.size());
    file.insert(file.end(), tail.begin(), tail.end());
}

// a block's value count has to fit the decoder's signed 32-bit arithmetic
uint32_t ofr_effective_block_frames(const OFR_EncodeParams& params, uint64_t frames, int channels) {
    const uint64_t limit = (1u << 30) / (uint32_t)channels;
    uint64_t block = params.block_frames ? params.block_frames : std::max<uint64_t>(frames, 1);
    return (uint32_t)std::min(block, limit);
}

void ofr_parallel_for(size_t count, uint32_t threads, const std::function<void(size_t)>& job) {
    std::atomic<size_t> next{0};
    std::exception_ptr failure;
    std::mutex failure_lock;

    auto worker = [&] {
        OFR_ScopedFpEnv fp_env;
        for (size_t i = next++; i < count; i = next++) {
            try {
                job(i);
            } catch (...) {
                std::lock_guard<std::mutex> lock(failure_lock);
                if (!failure) failure = std::current_exception();
                next = count;
            }
        }
    };

    size_t extra = std::min<size_t>(count, std::max(threads, 1u)) - (count ? 1 : 0);
    std::vector<std::thread> pool;
    for (size_t t = 0; t < extra; t++) pool.emplace_back(worker);
    worker();
    for (std::thread& t : pool) t.join();
    if (failure) std::rethrow_exception(failure);
}

OFR_EncodeParams ofr_preset_params(int level) {
    static const int mono_orders[]   = {12, 12, 24, 36, 12, 12, 24, 24, 36, 48, 64};
    static const int stereo_orders[] = { 0,  0,  1,  2,  0,  0,  1,  1,  2,  3,  4};
    OFR_EncodeParams p;
    p.search = level >= OFR_PRESET_MAX;
    level = std::clamp(level, 0, 10);
    p.mono_order = mono_orders[level];
    p.stereo_order_idx = stereo_orders[level];
    p.pred = level >= 4 ? 3 : 1;
    p.cascade = std::max(level - 4, 0);
    p.ent = 2;
    p.tune = level >= 2;
    p.remap = level >= 1;
    p.block_frames = 1u << 20;
    return p;
}

static bool valid_params(const OFR_EncodeParams& p, int channels, int bps) {
    if (channels != 1 && channels != 2) return false;
    if (bps != 8 && bps != 16 && bps != 24 && bps != 32) return false;
    if (p.pred < 1 || p.pred > 3 || p.ent < 1 || p.ent > 3) return false;
    if (p.pred_weight < 2 || p.pred_weight > 4096 || p.ent_weight < 2 || p.ent_weight > 4096) return false;
    if (p.cascade < 0 || p.cascade >= OFR_CASCADE_COUNT || p.cascade_mu > 1023 || p.cascade_mu_rest > 1023) return false;
    if (channels == 1) return p.mono_order >= 1 && p.mono_order <= OFR_MAX_ORDER && p.mono_interval >= 1 && p.mono_interval <= 0x10000;
    if (p.stereo_interval_idx < 0 || p.stereo_interval_idx > 6 || p.stereo_order_idx < 0 || p.stereo_order_idx > 30) return false;
    int max_order = DAT_00326220[p.stereo_order_idx], right_order = DAT_00326200[p.stereo_order_idx];
    return max_order >= 1 && max_order <= OFR_MAX_ORDER && right_order <= max_order - right_order;
}

bool ofr_encode(const int32_t* samples, uint64_t frames, int channels, uint32_t samplerate, int bps,
                const OFR_EncodeParams& params, std::vector<uint8_t>& file,
                const std::vector<uint8_t>& head, const std::vector<uint8_t>& tail) {
    if (!valid_params(params, channels, bps)) return false;

    static constexpr uint8_t signed_type[] = {1, 3, 5, 7};   // SINT8..SINT32
    const uint8_t sample_type = (uint8_t)(signed_type[bps / 8 - 1] - (params.unsigned_samples ? 1 : 0));

    const uint32_t per_block = ofr_effective_block_frames(params, frames, channels);
    const size_t block_count = frames ? (size_t)((frames + per_block - 1) / per_block) : 1;
    std::vector<OFR_EncodedBlock> blocks(block_count);

    ofr_parallel_for(block_count, params.threads, [&](size_t i) {
        uint64_t first = (uint64_t)i * per_block;
        uint32_t n = (uint32_t)std::min<uint64_t>(per_block, frames - first);
        blocks[i] = ofr_encode_comp_block(samples + first * (uint64_t)channels, n, channels, bps, sample_type, params);
    });

    ofr_assemble_file(false, frames * (uint64_t)channels, sample_type, channels, samplerate, blocks, file, head, tail);
    return true;
}
