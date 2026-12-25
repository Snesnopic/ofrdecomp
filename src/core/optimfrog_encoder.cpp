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

// ---- fast entropy encoder (dual of OFR_EntropyDecoder fast path) ----
struct FastCtxE {
    std::vector<uint32_t> freqs;
    uint32_t num_symbols = 0, num_nodes = 0, total_freq = 0, limit = 0;
};
static uint32_t fast_rebuild(std::vector<uint32_t>& f, uint32_t node, uint32_t nn) {
    if (node < nn) { uint32_t l = fast_rebuild(f, node*2, nn), r = fast_rebuild(f, node*2+1, nn); f[node] = l; return l + r; }
    return f[node];
}
static void fast_ctx_init(FastCtxE& c, uint32_t ns, uint32_t limit) {
    c.num_symbols = ns; uint32_t nn = 1; while (nn < ns) nn <<= 1;
    c.num_nodes = nn; c.limit = limit; c.freqs.assign(nn*2, 0u);
    for (uint32_t i = 0; i < ns; i++) c.freqs[nn+i] = 1u;
    c.total_freq = ns; fast_rebuild(c.freqs, 1, nn);
}
static void fast_ctx_halve(FastCtxE& c) {
    c.total_freq = 0;
    for (uint32_t i = 0; i < c.num_symbols; i++) { uint32_t& f = c.freqs[c.num_nodes+i]; f = ((f-1u)>>1)+1u; c.total_freq += f; }
    fast_rebuild(c.freqs, 1, c.num_nodes);
}

struct FastEntropyEncoder {
    std::vector<FastCtxE> ctx;   // shared across channels (as in the decoder)
    double weight = 0, weight2 = 0;
    void init(uint32_t bit_depth, uint32_t w) {
        weight = (double)(w - 1) / (double)w;
        weight2 = 1.0 - weight;   // as in the decoder: for a w that isn't a power of two, 1/w differs
        uint32_t num_contexts = bit_depth * 2u;
        uint32_t per = (bit_depth < 4u) ? (1u << bit_depth) : (bit_depth * 8u - 0x10u);
        ctx.assign(num_contexts, FastCtxE());
        for (uint32_t i = 0; i < num_contexts; i++) fast_ctx_init(ctx[i], per, 0x8000u);
    }
    void encode_sample(OFR_RangeEncoder& enc, double& var, int32_t residual) {
        uint32_t value = (residual >= 0) ? ((uint32_t)residual << 1) : (((0u - (uint32_t)residual) << 1) - 1u);
        uint64_t vbits; std::memcpy(&vbits, &var, 8);
        uint32_t idx = (uint32_t)((vbits >> 52) + 0xfffffc01u);
        FastCtxE& c = ctx[idx];

        uint32_t symbol, group = 0, extra = 0;
        if (value < 8u) { symbol = value; }
        else {
            uint32_t lg = (uint32_t)std::bit_width(value) - 1u;   // floor(log2(value))
            group = lg - 3u;
            uint32_t r = value - (1u << (group + 3u));
            uint32_t j = r >> group;
            extra = r & ((1u << group) - 1u);
            symbol = 8u + (group << 3) + j;
        }

        // encode symbol via the same tree walk + increments as fast_decode_sample
        uint32_t step = enc.range / c.total_freq;
        auto& f = c.freqs;
        int L = 0; while ((1u << L) < c.num_nodes) L++;
        uint32_t target = c.num_nodes + symbol;
        uint32_t node = 1, acc = 0;
        for (int i = L - 1; i >= 0; i--) {
            if (((target >> i) & 1u) == 0) { f[node] += 2u; node = 2*node; }
            else { acc += f[node]; node = 2*node + 1; }
        }
        uint32_t leaf_freq = f[node];
        enc.low += (uint64_t)acc * step;
        enc.range = (acc + leaf_freq < c.total_freq) ? (step * leaf_freq) : (enc.range - acc * step);
        enc.renorm();
        f[node] += 2u;
        c.total_freq += 2u;
        if (c.limit <= c.total_freq) fast_ctx_halve(c);

        if (symbol >= 8u) enc.encode_bits(group, extra);

        var = (double)value * (double)value * weight2 + weight2 + var * weight;
    }
};

// ---- slow entropy encoder (dual of OFR_EntropyDecoder::decode_one_sample, FUN_00109ab0) ----
static inline int floor_log2_u(uint32_t x) { return std::bit_width(x) - 1; }
struct SlowEntropyEncoder {
    OFR_ModelContext master;   // 32-symbol tree (leaves == num_nodes == 32), increment 2
    double weight = 0, weight2 = 0;
    uint32_t bit_depth = 0;
    void init(uint32_t bd, uint32_t w) {
        weight = (double)(w - 1) / (double)w;
        weight2 = 1.0 - weight;   // matches decoder's derivation (1-ULP off vs 1/w); see decoder fix
        bit_depth = bd;
        master.init(32u, 0x8000u);
    }
    void encode_sample(OFR_RangeEncoder& enc, double& var, int32_t residual) {
        uint32_t raw_val = (residual >= 0) ? ((uint32_t)residual << 1) : (((0u - (uint32_t)residual) << 1) - 1u);
        uint32_t uVar6 = ((uint32_t)(int64_t)var >> 2) & 0x3fffffffu;
        uint32_t uVar16 = uVar6 + 1u;
        bool escape = false;
        if (uVar16 < 0x4001u) {
            uint32_t q = raw_val / uVar16;
            if (q < 31u) {
                enc.encode_symbol(master, q);
                enc.encode_uniform(uVar16, raw_val - q * uVar16);
            } else {
                enc.encode_symbol(master, 31u);
                uVar16 = uVar16 * 31u; escape = true;
            }
        } else {
            int iVar14 = floor_log2_u(uVar16);
            uint32_t sym2 = raw_val >> iVar14;
            if (sym2 < 31u) {
                enc.encode_symbol(master, sym2);
                enc.encode_bits((uint32_t)iVar14, raw_val & ((1u << iVar14) - 1u));
            } else {
                enc.encode_symbol(master, 31u);
                uVar16 = 0x1fu << iVar14; escape = true;
            }
        }
        if (escape) {
            int new_bits = floor_log2_u(uVar16);
            uint32_t remaining = bit_depth - (uint32_t)new_bits;
            int total_bits = floor_log2_u(raw_val);
            enc.encode_uniform(remaining, (uint32_t)(total_bits - new_bits));
            enc.encode_bits((uint32_t)total_bits, raw_val - (1u << total_bits));
        }
        // no clamp: raw_val is always treated as non-negative, matching the decoder fix
        var = var * weight + (double)(uint64_t)raw_val * weight2;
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

    static uint32_t zigzag(int32_t r) { return (r >= 0) ? ((uint32_t)r << 1) : (((0u - (uint32_t)r) << 1) - 1u); }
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

namespace {
// the samples of a block as the predictors see them: when a channel only uses multiples of some
// step (24-bit files holding 16-bit audio), post=1 divides them out
struct Block {
    const int32_t* samples;      // interleaved
    uint32_t frames;
    int channels, bps;
    int raw_mn[2] = {0, 0}, raw_mx[2] = {0, 0}, offset[2] = {0, 0};
    uint32_t mult[2] = {1, 1};
    int mn[2] = {0, 0}, mx[2] = {0, 0};
    int data_bits = 0, sh = 0;
    std::vector<int32_t> scaled;

    Block(const int32_t* s, uint32_t n, int ch, int bits) : samples(s), frames(n), channels(ch), bps(bits) {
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
    Block(const Block&) = delete;
    Block& operator=(const Block&) = delete;

    int32_t coded(int c, int32_t v) const { return (int32_t)(((int64_t)v - offset[c]) / (int64_t)mult[c]); }
    int32_t residual(int c, int sample, int prediction) const {
        int clamped = std::max(mn[c], std::min(prediction, mx[c]));
        return ofr_wrap_add(sample, (int32_t)(0u - (uint32_t)clamped), sh);
    }
};

struct Range { uint32_t first, count; };   // frames
} // namespace

static int lpc_max_order(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326220[p.stereo_order_idx] : p.mono_order;
}
static int lpc_right_order(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326200[p.stereo_order_idx] : 0;
}
static int lpc_interval(const OFR_EncodeParams& p, int channels) {
    return channels == 2 ? DAT_00326238[p.stereo_interval_idx] : p.mono_interval;
}

static std::vector<int32_t> lpc_residuals(const Block& b, const OFR_EncodeParams& p, Range range) {
    const double damping = (double)(p.pred_weight - 1) / (double)p.pred_weight;
    const int order = lpc_max_order(p, b.channels), interval = lpc_interval(p, b.channels);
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
    pd->init(damping, order, order - lpc_right_order(p, 2), (uint32_t)interval);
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
    const double decay = (double)CASCADE_DECAY / 1024.0;
    const int32_t* samples = b.samples + (size_t)range.first * (size_t)b.channels;
    std::vector<int32_t> res((size_t)range.count * (size_t)b.channels);
    if (b.channels == 1) {
        OFR_PredictorCascadeMono pd;
        pd.setup_for_encode(b.mn[0], b.mx[0], decay, c.window, 1u << c.solve_shift, CASCADE_SOLVE_DELAY,
                            c.size1, cascade_steps(c, p));
        for (size_t i = 0; i < res.size(); i++) {
            const int v = samples[i];
            res[i] = b.residual(0, v, pd.cascade_predict());
            pd.cascade_update((double)v);
        }
        return res;
    }
    auto pd = std::make_unique<OFR_PredictorCascadeStereo>();
    pd->setup_for_encode(b.mn[0], b.mx[0], b.mn[1], b.mx[1], decay, c.window, 1u << c.solve_shift,
                         CASCADE_SOLVE_DELAY, c.size1, c.size2, cascade_steps(c, p));
    for (size_t i = 0; i < res.size(); i += 2) {
        const int l = samples[i], r = samples[i + 1];
        res[i] = b.residual(0, l, pd->sub_predict(pd->casL, pd->ringsA, pd->ringsB));
        pd->sub_update(pd->casL, pd->ringsA, pd->ringsB, (double)l);
        res[i + 1] = b.residual(1, r, pd->sub_predict(pd->casR, pd->ringsB, pd->ringsA));
        pd->sub_update(pd->casR, pd->ringsB, pd->ringsA, (double)r);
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

static void write_lpc(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels) {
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

static void encode_entropy(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels, int data_bits,
                           const std::vector<int32_t>& res) {
    const size_t count = res.size();
    if (p.ent == 3) {
        AcmEncoder acm;
        acm.init(enc, (uint32_t)data_bits, res, (size_t)channels);
        for (size_t i = 0; i < count; i++)
            acm.encode_sample(enc, acm.chans[channels == 2 ? (i & 1) : 0], AcmEncoder::zigzag(res[i]));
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

static size_t entropy_size(const OFR_EncodeParams& p, int channels, int data_bits, const std::vector<int32_t>& res) {
    OFR_RangeEncoder enc;
    encode_entropy(enc, p, channels, data_bits, res);
    return enc.out.size();
}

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
        const size_t first = (size_t)(lpc_max_order(p, b.channels) - lpc_right_order(p, b.channels) + 1);
        const size_t segment = (size_t)lpc_interval(p, b.channels);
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

static OFR_EncodeParams fit_predictors(const Block& b, OFR_EncodeParams p) {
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

static void fit_entropy(const Block& b, Prediction& prediction, bool any_coder) {
    OFR_EncodeParams best = prediction.params;
    size_t best_size = SIZE_MAX;
    auto consider = [&](const OFR_EncodeParams& p) {
        const size_t size = entropy_size(p, b.channels, b.data_bits, prediction.res);
        if (size < best_size) { best_size = size; best = p; }
    };
    OFR_EncodeParams p = prediction.params;
    if (any_coder) {
        p.ent = 3;
        consider(p);
        p.ent = 2;
    }
    if (p.ent != 3) {
        for (int ent : {1, 2}) {
            p.ent = ent;
            for (uint32_t weight : {24u, 32u, 48u, 64u, 96u}) { p.ent_weight = weight; consider(p); }
        }
    }
    prediction.params = best;
}

static std::vector<uint8_t> write_block(const Block& b, uint8_t sample_type, const Prediction& prediction) {
    const OFR_EncodeParams& p = prediction.params;
    OFR_RangeEncoder enc;
    const uint32_t mask = (b.bps >= 32) ? 0xffffffffu : ((1u << b.bps) - 1u);
    for (int c = 0; c < b.channels; c++) {
        const bool plain = b.mult[c] == 1;
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.raw_mn[c] & mask);
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.raw_mx[c] & mask);
        enc.encode_bits(1, plain ? 0 : 1);
        if (plain) continue;
        enc.encode_split((uint32_t)b.bps, b.mult[c] & mask);
        enc.encode_split((uint32_t)b.bps, (uint32_t)b.offset[c] & mask);
    }
    if (p.pred != 2) write_lpc(enc, p, b.channels);
    if (p.pred != 1) write_cascade(enc, p, b.channels == 2);
    if (p.pred == 3) write_schedules(enc, prediction.schedules);
    encode_entropy(enc, p, b.channels, b.data_bits, prediction.res);
    enc.flush();

    uint32_t values = b.frames * (uint32_t)b.channels;
    uint16_t reserved = (uint16_t)(((uint16_t)p.ent << 11) | ((uint16_t)p.pred << 6) | 1u);   // ent, pred, post=1

    std::vector<uint8_t> payload;                       // D-4 bytes (everything after the CRC field)
    payload.reserve(enc.out.size() + 16);
    ofr_put32(payload, values);
    payload.push_back(sample_type);
    payload.push_back((uint8_t)(b.channels - 1));
    payload.push_back((uint8_t)(reserved & 0xff)); payload.push_back((uint8_t)(reserved >> 8));
    payload.push_back(0x85);                            // encoder ID byte 0 (decoder skips it)
    payload.insert(payload.end(), enc.out.begin(), enc.out.end());   // range stream (out[0] = dummy b0)

    std::vector<uint8_t> comp;
    comp.reserve(payload.size() + 12);
    put_tag(comp, OFR_TAG_COMP);
    ofr_put32(comp, 4 + (uint32_t)payload.size());
    ofr_put32(comp, ofr_crc32(payload.data(), payload.size()));
    comp.insert(comp.end(), payload.begin(), payload.end());
    return comp;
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
    OFR_EncodedBlock block;
    for (const OFR_EncodeParams& c : params.search ? search_candidates(params) : std::vector<OFR_EncodeParams>{params}) {
        Prediction prediction = predict_block(source, tune ? fit_predictors(source, c) : c);
        if (tune) fit_entropy(source, prediction, params.search);
        std::vector<uint8_t> comp = write_block(source, sample_type, prediction);
        if (block.comp.empty() || comp.size() < block.comp.size()) block.comp = std::move(comp);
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
