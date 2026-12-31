#ifndef OPTIMFROG_ENCODER_H
#define OPTIMFROG_ENCODER_H

#include <cstdint>
#include <functional>
#include <stdexcept>
#include <vector>
#include "optimfrog_decoder.h"

// what the encoder writes into a block. every value ends up in the bitstream and the decoder reads
// it back, so none of this has to match what the reference encoder would have picked.
constexpr int OFR_CASCADE_COUNT = 8;

struct OFR_EncodeParams {
    int pred = 1;                       // 1 LPC, 2 cascade NLMS, 3 LPC + cascade NLMS
    int ent = 1;                        // 1 fast, 2 slow, 3 ACM
    int mono_order = 64;                // mono LPC order
    int mono_interval = 128;            // mono weight update interval
    int stereo_order_idx = 1;           // index into the stereo order tables
    int stereo_interval_idx = 2;        // index into the update interval table
    uint32_t pred_weight = 256;         // LPC covariance window
    int cascade = 2;                    // pred=2/3 cascade size: 0 to 6 as in the reference's presets 4 to 10, 7 is larger
    uint32_t cascade_mu = 80;           // step of the longest cascade stage, in 1/1000
    uint32_t cascade_mu_rest = 100;     // step of the other stages but the first
    uint32_t ent_weight = 32;           // ent=1/2 variance window
    uint32_t block_frames = 0;          // frames per COMP block, 0 for as few blocks as possible
    uint32_t threads = 1;               // blocks encoded in parallel
    bool tune = false;                  // per block, fit the weights and the cascade steps to the signal
    bool search = false;                // per block, tune and also pick the predictor and the entropy coder
    bool remap = false;                 // per block, try post=2 value remap and keep it when smaller
    bool unsigned_samples = false;      // tag the file as UINTn; samples are still passed biased to signed
};

// levels 0 to 10 use the predictors of the reference's presets, OFR_PRESET_MAX also searches, with a
// cascade larger than any of the reference's. out of range levels are clamped
constexpr int OFR_PRESET_MAX = 11;
OFR_EncodeParams ofr_preset_params(int level);

// public encoder entry points. samples are interleaved, sign-extended to 32 bits. head/tail are
// opaque bytes embedded verbatim in the HEAD/TAIL container blocks (--headersize/--tailsize
// equivalents), restored bit-exact around the decoded PCM at decode time.
bool ofr_encode(const int32_t* samples, uint64_t frames, int channels, uint32_t samplerate, int bps,
                const OFR_EncodeParams& params, std::vector<uint8_t>& file,
                const std::vector<uint8_t>& head = {}, const std::vector<uint8_t>& tail = {});

// IEEE Float (.off, "OFRX")
bool ofr_encode_float(const float* samples, uint64_t frames, int channels, uint32_t samplerate,
                      const OFR_EncodeParams& params, std::vector<uint8_t>& file,
                      const std::vector<uint8_t>& head = {}, const std::vector<uint8_t>& tail = {});

// DualStream (.ofs lossy, optional .ofc correction) parameters. defaults match ofs --quality 3
struct OFR_DualStreamParams {
    double quality = 3.0;               // used when bitrate_kbps <= 0
    double bitrate_kbps = 0.0;          // > 0 enables per-block rate control
    bool ans = false;                   // adaptive noise shaping (--ans)
    uint32_t weight_param = 125;        // frames per step-schedule entry (ofs fixed: 125)
    int mono_order = 24;                // mono LPC order (ofs normal: 24)
    int mono_interval = 128;            // mono LPC weight update interval
    int stereo_order_idx = 1;           // stereo LPC order index (ofs normal: 1 -> 24/8)
    int stereo_interval_idx = 2;        // stereo LPC update interval index (2 -> 128)
    uint32_t pred_weight = 256;         // initial/fixed LPC covariance window
    int ent = 2;                        // 1 fast, 2 slow
    uint32_t ent_weight = 32;           // initial/fixed entropy variance window
    uint32_t block_frames = 0;          // 0 -> ofs default (882000 / channels)
    uint32_t threads = 1;               // blocks encoded in parallel
    bool tune = true;                   // per block, fit pred_weight, entropy coder and ent_weight
    bool unsigned_samples = false;      // tag the file as UINTn; samples still biased to signed
};

bool ofr_encode_dualstream(const int32_t* samples, uint64_t frames, int channels, uint32_t samplerate, int bps,
                           const OFR_DualStreamParams& params, std::vector<uint8_t>& file,
                           std::vector<uint8_t>* correction = nullptr,
                           const std::vector<uint8_t>& head = {}, const std::vector<uint8_t>& tail = {},
                           std::vector<int32_t>* reconstructed = nullptr);

// the pieces shared by the integer, float and dualstream encoders
struct OFR_EncodedBlock { std::vector<uint8_t> comp, deta; };
OFR_EncodedBlock ofr_encode_comp_block(const int32_t* samples, uint32_t frames, int channels, int bps,
                                       uint8_t sample_type, const OFR_EncodeParams& params);
void ofr_assemble_file(bool is_float, uint64_t total_values, uint8_t sample_type, int channels, uint32_t samplerate,
                       const std::vector<OFR_EncodedBlock>& blocks, std::vector<uint8_t>& file,
                       const std::vector<uint8_t>& head, const std::vector<uint8_t>& tail);
uint32_t ofr_effective_block_frames(const OFR_EncodeParams& params, uint64_t frames, int channels);
// runs job(0..count-1) on up to `threads` threads, each with the default FP environment
void ofr_parallel_for(size_t count, uint32_t threads, const std::function<void(size_t)>& job);
void ofr_put32(std::vector<uint8_t>& o, uint32_t v);

// range encoder: exact dual of OFR_RangeCoder (decoder). 31-bit window to match the
// decoder's post-init range of 0x80000000 (7-bit init + byte renorm at 0x800001).
// carry-counting byte emission (cache + run-of-0xff).
struct OFR_RangeEncoder {
    std::vector<uint8_t> out;
    uint64_t low = 0;
    uint32_t range = 0x80000000u;
    uint8_t cache = 0;
    uint64_t cache_size = 1;   // canonical: first emitted byte is the dummy b0 (decoder ignores it)

    void shift_low() {
        uint32_t carry = (uint32_t)(low >> 31);            // 0 or 1
        uint32_t win = (uint32_t)(low & 0x7FFFFFFFu);
        if (carry != 0 || win < 0x7F800000u) {
            uint8_t temp = cache;
            do { out.push_back((uint8_t)(temp + carry)); temp = 0xFF; } while (--cache_size);
            cache = (uint8_t)((win >> 23) & 0xFF);
        }
        cache_size++;
        low = (uint64_t)((win << 8) & 0x7FFFFFFFu);
    }

    void renorm() {
        while (range < 0x800001u) {
            // a zero range never grows back: stop instead of writing output forever
            if (range == 0) throw std::logic_error("range encoder out of range");
            shift_low();
            range <<= 8;
        }
    }

    // dual of decode_uniform(max_val)
    void encode_uniform(uint32_t max_val, uint32_t val) {
        if (max_val == 0) return;
        uint32_t step = range / max_val;
        low += (uint64_t)val * step;
        range = (val < max_val - 1) ? step : (range - val * step);
        renorm();
    }

    // dual of read_uniform_bits_internal(bits)
    void encode_bits_internal(uint32_t bits, uint32_t val) {
        if (bits == 0) return;
        uint32_t step = range >> bits;
        uint32_t max_val = (1u << bits) - 1;
        low += (uint64_t)val * step;
        range = (val < max_val) ? step : (range - val * step);
        renorm();
    }

    // dual of read_uniform_bits(bits): low 12-bit chunks first
    void encode_bits(uint32_t bits, uint32_t value) {
        uint32_t shift = 0;
        while (bits > 12) {
            encode_bits_internal(12, (value >> shift) & 0xFFFu);
            shift += 12;
            bits -= 12;
        }
        if (bits > 0) {
            encode_bits_internal(bits, (value >> shift) & ((1u << bits) - 1));
        }
    }

    // dual of read_uniform_split(bits)
    void encode_split(uint32_t bits, uint32_t value) {
        if (bits <= 12) { encode_bits(bits, value); return; }
        encode_bits(12, value & 0xFFFu);
        encode_split(bits - 12, value >> 12);
    }

    void encode_symbol(OFR_SymbolTable& table, uint32_t sym) {
        const uint32_t total = table.total, step = range / total;
        const OFR_SymbolTable::Slot s = table.take_symbol(sym);
        low += (uint64_t)s.start * step;
        range = s.start + s.freq < total ? step * s.freq : range - s.start * step;
        renorm();
        table.halve();
    }

    // dual of decode_symbol: replicate the exact tree walk + freq updates for the target sym
    void encode_symbol(OFR_ModelContext& ctx, uint32_t sym) {
        uint32_t step = range / ctx.total_freq;
        int L = 0; while ((1u << L) < ctx.num_nodes) L++;   // num_nodes = 2^L
        uint32_t target = ctx.num_nodes + sym;
        uint32_t node = 1, acc = 0;
        for (int i = L - 1; i >= 0; i--) {
            if (((target >> i) & 1u) == 0) { ctx.freqs[node] += 2; node = 2 * node; }
            else { acc += ctx.freqs[node]; node = 2 * node + 1; }
        }
        uint32_t freq = ctx.freqs[node];
        low += (uint64_t)acc * step;
        range = (acc + freq < ctx.total_freq) ? (step * freq) : (range - acc * step);
        renorm();
        ctx.freqs[node] += 2;
        ctx.total_freq += 2;
        if (ctx.total_freq >= ctx.limit) ctx.halve_freqs();
    }

    // dual of read_golomb (note: this golomb never emits 1 — values are 0, 2, 3, 4, ...)
    void encode_golomb(uint32_t v) {
        if (v == 0) { encode_bits_internal(1, 1); return; }
        int k = 0; while ((1u << (k + 1)) <= v) k++;
        for (int i = 0; i < k; i++) encode_bits_internal(1, 0);
        encode_bits_internal(1, 1);
        encode_bits(k, v & ((1u << k) - 1));
    }

    void flush() {
        for (int i = 0; i < 5; i++) shift_low();
    }
};

// the samples of a block as the predictors see them: when a channel only uses multiples of some
// step (24-bit files holding 16-bit audio), post=1 divides them out; post=2 packs sparse values
struct OFR_Block {
    const int32_t* samples = nullptr;      // interleaved
    uint32_t frames = 0;
    int channels = 0, bps = 0;
    int post_type = 1;
    int raw_mn[2] = {0, 0}, raw_mx[2] = {0, 0}, offset[2] = {0, 0};
    uint32_t mult[2] = {1, 1};
    int mn[2] = {0, 0}, mx[2] = {0, 0};
    int data_bits = 0, sh = 0;
    std::vector<int32_t> scaled;
    OFR_RangeEncoder post2_header;

    OFR_Block() = default;
    OFR_Block(const int32_t* s, uint32_t n, int ch, int bits);
    OFR_Block(const OFR_Block&) = delete;
    OFR_Block& operator=(const OFR_Block&) = delete;

    int32_t coded(int c, int32_t v) const { return (int32_t)(((int64_t)v - offset[c]) / (int64_t)mult[c]); }
    int32_t residual(int c, int sample, int prediction) const {
        int clamped = (prediction < mn[c]) ? mn[c] : (prediction > mx[c] ? mx[c] : prediction);
        return ofr_wrap_add(sample, (int32_t)(0u - (uint32_t)clamped), sh);
    }
};

// shared LPC, post=1, entropy, fitting, and COMP container helpers (defined in optimfrog_encoder.cpp)
int ofr_lpc_max_order(const OFR_EncodeParams& p, int channels);
int ofr_lpc_right_order(const OFR_EncodeParams& p, int channels);
int ofr_lpc_interval(const OFR_EncodeParams& p, int channels);
void ofr_write_post1(OFR_RangeEncoder& enc, const OFR_Block& b);
void ofr_write_lpc(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels);
void ofr_encode_entropy(OFR_RangeEncoder& enc, const OFR_EncodeParams& p, int channels, int data_bits,
                        const std::vector<int32_t>& res);
OFR_EncodeParams ofr_fit_predictors(const OFR_Block& b, OFR_EncodeParams p);
void ofr_fit_entropy(const OFR_Block& b, OFR_EncodeParams& p, const std::vector<int32_t>& res, bool any_coder);
std::vector<uint8_t> ofr_wrap_comp_block(uint32_t values, uint8_t sample_type, int channels, int post_type,
                                         int pred_type, int ent_type, const std::vector<uint8_t>& range_bytes);

#endif
