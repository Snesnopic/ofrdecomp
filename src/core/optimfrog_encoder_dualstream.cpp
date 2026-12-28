// DualStream (.ofs) pred_type=4 encoder. matches ofs v5.100 step schedule generation
// (FUN_10001ba30 mono, FUN_10001cf40 stereo) and reuses the lossless encoder's post=1,
// LPC, entropy, and fitting helpers.
#include "../../include/optimfrog_decoder.h"
#include "../../include/optimfrog_encoder.h"
#include "../../include/optimfrog_tables.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace {

// ofs v5.100 constants (image base 0x100000000)
constexpr int ANALYZE_ORDER = 16;                         // 0x10001bba0 / 0x10001d1f0
constexpr int LOOK_WINDOWS = 32;                          // 0x10001bba0: 32 lookbehind + 32 lookahead windows
constexpr uint32_t DEFAULT_BLOCK_VALUES = 882000u;        // 0x1000494b0: --seek normal (20 * 44100)
constexpr double UNDERFLOW_THR = 9.31322574615478515625e-10;   // 2^-30, 0x10003d258
constexpr double ENERGY_GATE = 0.5;                       // 0x10003cdc8
constexpr double PIVOT_THR = 7.62939453125e-06;           // 2^-17, 0x10003d250
constexpr double EMA_ALPHA = 0.25;                        // 0x10003ce08 / 0x10003d220
constexpr double EMA_DECAY = 0.75;                        // 0x10003d1b8 / 0x10003d230
constexpr int32_t MAX_CORR_STEP = 0x800000;               // range coder min range is 0x800001 -> max_val <= 0x800001

// --ans noise-shaping constants (FUN_10001b550 / FUN_10001b690 / FUN_1000340e0)
constexpr double ANS_MAX_GAIN = 4.0;                      // [opts + 0xa8] = 4.0
constexpr double ANS_MIN_VAL_FLOOR = 9.5367431640625e-07; // 2^-20, 0x10003d1a0
constexpr double ANS_MAX_INV_SQ = 1048576.0;              // 2^20, 0x10003d1a8
constexpr double ANS_POLE_SCALE = 0.9375;                 // 15/16, 0x10003d1b0
constexpr double ANS_GAMMA_LO = 0.125;                    // 0x10003cde0
constexpr int ANS_BSEARCH_ITERS = 16;                     // 0x10001b83a

// --bitrate rate-control constants (FUN_100034190, 0x10003cdc0..0x10003d3b0)
constexpr double BR_INIT_QUALITY = 3.0;                   // FUN_1000340e0 default quality -> factor = 2^1.5
constexpr double BR_LOG2E = 1.4426950408889634;           // 0x10003cdd8
constexpr double BR_QUAD_A = 3.4969000000000006;          // 0x10003d380 (1.87^2)
constexpr double BR_QUAD_C = 988.976704;                  // 0x10003d388 (31.448^2)
constexpr double BR_QUAD_B = 117.61552;                   // 0x10003d390 (2 * 1.87 * 31.448)
constexpr double BR_QUAD_K = 3.74;                        // 0x10003d398 (2 * 1.87)
constexpr double BR_LIN_B = 31.448;                       // 0x10003d3b0 (-31.448 at 0x10003d3a0)
constexpr double BR_LIN_A = 1.87;                         // 0x10003d3a8
constexpr double BR_MIN_QUALITY = 1.0;                    // 0x10003cdc0
constexpr double BR_MAX_QUALITY = 100.0;                  // guards exp2 overflow on huge target bitrates
constexpr int BR_MAX_RETRIES = 6;                         // 0x100034ebc

// exact short-window covariance LPC (FUN_100029ab0 + FUN_1000298d0 + FUN_100029500)
template <int ORD>
void fit_window_lpc(const double* sig, size_t base, int wlen, double coef[ORD]) {
    double r[ORD + 1] = {};
    for (int t = 0; t < wlen; t++) {
        const double x0 = sig[base + (size_t)t];
        for (int k = 0; k <= ORD; k++) r[k] += x0 * sig[base + (size_t)t - (size_t)k];
    }
    if (r[0] < UNDERFLOW_THR && r[0] != 0.0) std::memset(r, 0, sizeof(r));
    if (r[0] < ENERGY_GATE) {
        std::memset(coef, 0, sizeof(double) * ORD);
        coef[0] = 1.0;
        return;
    }

    double p[ORD], q[ORD];
    for (int i = 0; i < ORD; i++) {
        p[i] = sig[base - 1u - (size_t)i];
        q[i] = sig[base + (size_t)wlen - 1u - (size_t)i];
    }

    double A[ORD][ORD];
    for (int i = 0; i < ORD; i++) A[i][0] = r[i] - q[i] * q[0] + p[i] * p[0];
    for (int i = 1; i < ORD; i++) {
        for (int j = 1; j <= i; j++) A[i][j] = A[i - 1][j - 1] - q[i] * q[j] + p[i] * p[j];
    }
    for (int i = 0; i < ORD; i++) coef[i] = r[i + 1];

    // in-place LDLT. the order of the products matters: another one moves a step by 1 now and then
    double D[ORD];
    bool ok = true;
    for (int i = 0; i < ORD; i++) {
        for (int j = 0; j < i; j++) {
            double s = A[i][j];
            for (int k = 0; k < j; k++) s -= A[i][k] * D[k] * A[j][k];
            A[i][j] = s / D[j];
        }
        double d = A[i][i];
        A[i][i] = 1.0;
        for (int k = 0; k < i; k++) d -= A[i][k] * A[i][k] * D[k];
        D[i] = d;
        if (std::abs(d) < PIVOT_THR) { ok = false; break; }
    }
    if (ok) {
        for (int i = 1; i < ORD; i++) {
            double v = coef[i];
            for (int k = 0; k < i; k++) v -= A[i][k] * coef[k];
            coef[i] = v;
        }
        coef[ORD - 1] /= D[ORD - 1];
        for (int i = ORD - 2; i >= 0; i--) {
            double v = coef[i] / D[i];
            for (int k = i + 1; k < ORD; k++) v -= A[k][i] * coef[k];
            coef[i] = v;
        }
        return;
    }

    std::memset(coef, 0, sizeof(double) * ORD);
    int fb = 0;
    while (fb < ORD && r[0] != r[fb + 1]) fb++;
    coef[fb < ORD ? fb : 0] = 1.0;
}

// peak inverse-filter gain max_w 1 / |1 - a1*e^{-jw} - a2*e^{-j2w}| (FUN_10001b550)
double ans_peak_gain(double a1, double a2) {
    const double A = -4.0 * a2;
    const double B = -2.0 * a1 * (1.0 - a2);
    const double C = 1.0 + (a1 * a1 + (a2 * a2 + 2.0 * a2));
    double min_val;
    if (std::abs(A) < ANS_MIN_VAL_FLOOR) {
        min_val = std::min(A + B + C, A - B + C);
    } else {
        const double xv = B / (-2.0 * A);
        if (A < 0.0) {
            if (xv < -1.0) min_val = A + B + C;
            else if (xv > 1.0) min_val = A - B + C;
            else min_val = std::min(A + B + C, A - B + C);
        } else {
            if (xv < -1.0) min_val = A - B + C;
            else if (xv > 1.0) min_val = A + B + C;
            else min_val = (4.0 * A * C - B * B) / (4.0 * A);
        }
    }
    const double inv = (min_val < ANS_MIN_VAL_FLOOR) ? ANS_MAX_INV_SQ : (1.0 / min_val);
    return std::sqrt(inv);
}

// stabilize 2-tap AR filter inside unit circle and cap inverse gain at max_gain (FUN_10001b690)
void stabilize_ans(double& a1, double& a2, double max_gain) {
    if (a1 == 1.0 && a2 == 0.0) a1 = 0.0;
    const double disc = a1 * a1 + 4.0 * a2;
    double r1, r2;
    if (disc < 0.0) {
        r1 = r2 = std::sqrt(-a2);
    } else {
        const double sq = std::sqrt(disc);
        r1 = std::abs(0.5 * (a1 - sq));
        r2 = std::abs(0.5 * (a1 + sq));
    }
    if (r1 >= 1.0 || r2 >= 1.0) {
        const double s = ANS_POLE_SCALE / std::max(r1, r2);
        a1 *= s;
        a2 *= s * s;
    }
    if (ans_peak_gain(a1, a2) > max_gain) {
        double lo = ANS_GAMMA_LO, hi = 1.0;
        for (int it = 0; it < ANS_BSEARCH_ITERS; it++) {
            const double mid = (lo + hi) * 0.5;
            const double g = ans_peak_gain(a1 * mid, a2 * mid * mid);
            if (g > max_gain) hi = mid;
            else if (g < max_gain) lo = mid;
            else break;
        }
        a1 *= lo;
        a2 *= lo * lo;
    }
}

struct ChannelAnalysis {
    std::vector<double> rms;
    std::vector<double> a1;
    std::vector<double> a2;
};

// stage 1: per-window 16-tap LPC prediction residual RMS and optional 2-tap AR (--ans)
void analyze_channel(const int32_t* all_samples, uint64_t total_frames, uint64_t first_frame,
                     const OFR_Block& blk, int ch, int wlen, bool want_ans, ChannelAnalysis& out) {
    const int n_steps = blk.frames ? (int)((blk.frames + (uint32_t)wlen - 1u) / (uint32_t)wlen) : 0;
    const int n_win = n_steps + 2 * LOOK_WINDOWS;
    const size_t total_len = (size_t)ANALYZE_ORDER + (size_t)n_win * (size_t)wlen;

    // build padded channel signal: post=1 scaled inside this block, raw neighbors outside (0x1000345e5)
    std::vector<double> sig(total_len, 0.0);
    std::vector<int32_t> sig_i(total_len, 0);
    const int64_t rel_start = -(int64_t)LOOK_WINDOWS * wlen - ANALYZE_ORDER;
    const size_t stride = (size_t)blk.channels;
    for (size_t idx = 0; idx < total_len; idx++) {
        const int64_t rel = rel_start + (int64_t)idx;
        int32_t v = 0;
        if (rel >= 0 && rel < (int64_t)blk.frames) {
            v = blk.samples[(size_t)rel * stride + (size_t)ch];
        } else {
            const int64_t gf = (int64_t)first_frame + rel;
            if (gf >= 0 && gf < (int64_t)total_frames) v = all_samples[(size_t)gf * stride + (size_t)ch];
        }
        sig_i[idx] = v;
        sig[idx] = (double)v;
    }

    const int mn = blk.mn[ch], mx = blk.mx[ch];
    out.rms.resize((size_t)n_win);
    if (want_ans) {
        out.a1.resize((size_t)n_steps);
        out.a2.resize((size_t)n_steps);
    }
    for (int wi = 0; wi < n_win; wi++) {
        const size_t base = (size_t)ANALYZE_ORDER + (size_t)wi * (size_t)wlen;
        double coef[ANALYZE_ORDER];
        fit_window_lpc<ANALYZE_ORDER>(sig.data(), base, wlen, coef);

        if (want_ans && wi >= LOOK_WINDOWS && wi < LOOK_WINDOWS + n_steps) {
            double c2[2];
            fit_window_lpc<2>(sig.data(), base, wlen, c2);
            stabilize_ans(c2[0], c2[1], ANS_MAX_GAIN);
            const size_t j = (size_t)(wi - LOOK_WINDOWS);
            out.a1[j] = c2[0];
            out.a2[j] = c2[1];
        }

        double sq = 0.0;
        for (int t = 0; t < wlen; t++) {
            const size_t pos = base + (size_t)t;
            // grouped 4-tap accumulation matching FUN_1000297a0
            double lo = 0.0, hi = 0.0;
            for (int k = 0; k < ANALYZE_ORDER; k += 4) {
                hi += coef[k] * sig[pos - 1u - (size_t)k] + coef[k + 1] * sig[pos - 2u - (size_t)k];
                lo += coef[k + 2] * sig[pos - 3u - (size_t)k] + coef[k + 3] * sig[pos - 4u - (size_t)k];
            }
            int32_t pred = round_to_int32_cvtsd2si(lo + hi);
            pred = std::max(mn, std::min(pred, mx));
            const double err = (double)sig_i[pos] - (double)pred;
            sq += err * err;
        }
        out.rms[(size_t)wi] = std::sqrt(sq / (double)wlen);
    }
}

// stages 2..6: scale by factor, spike filter, 90th-percentile cap, bidirectional EMA, extract steps
int32_t build_schedule(const std::vector<double>& rms, double factor, int n_steps, bool has_corr,
                       std::vector<int32_t>& steps) {
    const size_t n_win = rms.size();
    std::vector<double> raw(n_win);
    for (size_t i = 0; i < n_win; i++) raw[i] = rms[i] / factor;

    // stage 3: causal 3-point spike suppression (0x10001c078)
    for (size_t i = 1; i + 1 < n_win; i++) raw[i] = std::min(raw[i], std::max(raw[i - 1], raw[i + 1]));

    // stage 4: cap at the (n_win / 10)-th largest value (0x10001c0d9)
    const size_t k = n_win / 10;
    std::vector<double> sorted = raw;
    const size_t target = n_win - 1 - k;
    std::nth_element(sorted.begin(), sorted.begin() + (std::ptrdiff_t)target, sorted.end());
    const double cap = sorted[target];
    for (double& v : raw) if (v > cap) v = cap;

    // stage 5: strictly-causal / anti-causal EMA minimum (0x10001c253)
    std::vector<double> smooth(n_win);
    double s = 0.0;
    for (size_t i = 0; i < n_win; i++) {
        smooth[i] = s;
        s = EMA_DECAY * s + EMA_ALPHA * raw[i];
    }
    s = 0.0;
    for (size_t i = n_win - 1; i >= 1; i--) {
        if (s < smooth[i]) smooth[i] = s;
        s = EMA_DECAY * s + EMA_ALPHA * raw[i];
    }

    // stage 6: truncate to int32 and clamp >= 1 (0x10001c30d); cap for .ofc range coder safety
    steps.resize((size_t)n_steps);
    int32_t max_step = 1;
    for (int j = 0; j < n_steps; j++) {
        int32_t st = trunc_to_int32_cvttsd2si(smooth[(size_t)(LOOK_WINDOWS + j)]);
        if (st < 1) st = 1;
        if (has_corr && st > MAX_CORR_STEP) st = MAX_CORR_STEP;
        steps[(size_t)j] = st;
        if (st > max_step) max_step = st;
    }
    return max_step;
}

// exact dual of StepDecoder in optimfrog_decoder_dualstream.cpp
struct StepEncoder {
    int32_t prev2 = 1, prev1 = 1;
    void write(OFR_RangeEncoder& enc, OFR_ModelContext& ctx, int32_t v) {
        const uint32_t pred = (uint32_t)prev1 * 2u - (uint32_t)prev2;
        const uint32_t delta = (uint32_t)v - pred;
        const uint32_t raw = (delta << 1) ^ (uint32_t)((int32_t)delta >> 31);
        const uint32_t sym = (raw == 0) ? 0u : (uint32_t)(std::bit_width(raw) - 1);
        enc.encode_symbol(ctx, sym);
        const uint32_t width = (sym == 0) ? 1u : sym;
        const uint32_t extra = (sym == 0) ? raw : (raw - (1u << sym));
        enc.encode_split(width, extra);
        prev2 = prev1;
        prev1 = v;
    }
};

// matches OFR_PostProcessor::decode for pred=4 without correction (full sample range clamp)
int32_t post1_lossy_sample(int32_t v, bool wide, uint32_t mult, int offset, int32_t mn, int32_t mx) {
    if (wide) {
        const int64_t s = (int64_t)mult * (int64_t)v + (int64_t)offset;
        if (s <= mn) return mn;
        return s > mx ? mx : (int32_t)s;
    }
    const int32_t s = (int32_t)(mult * (uint32_t)v + (uint32_t)offset);
    if (s <= mn) return mn;
    return s > mx ? mx : s;
}

void write_schedules(OFR_RangeEncoder& enc, uint32_t weight_param, int channels,
                     const std::vector<int32_t> sched[2]) {
    enc.encode_uniform(4096u, weight_param - 1u);
    OFR_ModelContext ctx32;
    ctx32.init(32u, 0x8000u);
    StepEncoder se[2];
    const size_t n = sched[0].size();
    for (size_t i = 0; i < n; i++) {
        se[0].write(enc, ctx32, sched[0][i]);
        if (channels == 2) se[1].write(enc, ctx32, sched[1][i]);
    }
}

// mode 0x10: exact dual of decode_corr_uniform in optimfrog_decoder_dualstream.cpp
inline void encode_corr_uniform(OFR_RangeEncoder& enc, int32_t step, int32_t idx, int32_t corr) {
    if (step & 1) {
        if (step == 1) return;
        enc.encode_uniform((uint32_t)step, (uint32_t)(corr + (step >> 1)));
        return;
    }
    if ((idx & 1) == 0) {
        enc.encode_uniform((uint32_t)step + 1u, (uint32_t)(corr + (step >> 1)));
        return;
    }
    if (step < 4) return;
    enc.encode_uniform((uint32_t)step - 1u, (uint32_t)(corr + (step >> 1) - 1));
}

// mode 0x11: exact dual of decode_corr_predicted in optimfrog_decoder_dualstream.cpp
inline void encode_corr_predicted(OFR_RangeEncoder& enc, OFR_ModelContext& ctx, OFR_DualStreamCorrPred& pred_state,
                                  int32_t step, int32_t corr) {
    const int32_t pred = pred_state.predict_and_advance();
    if (step != 1) {
        const uint32_t m = (uint32_t)step | 1u;
        const uint32_t delta = (uint32_t)corr - (uint32_t)pred;
        const uint32_t raw = (delta << 1) ^ (uint32_t)((int32_t)delta >> 31);
        const uint32_t q = raw / m;
        const uint32_t r = raw % m;
        if (q < 15u) {
            enc.encode_symbol(ctx, q);
        } else {
            enc.encode_symbol(ctx, 15u);
            const uint32_t excess = q - 15u;
            const uint32_t k = (excess == 0) ? 0u : (uint32_t)(std::bit_width(excess) - 1);
            enc.encode_bits(5u, k);
            const uint32_t width = (k == 0) ? 1u : k;
            const uint32_t extra = (k == 0) ? excess : (excess - (1u << k));
            enc.encode_split(width, extra);
        }
        enc.encode_uniform(m, r);
    }
    pred_state.update(corr);
}

// 2-tap error-feedback quantizer matching FUN_10002cb90 + clamping at 0x10001c6c4 / 0x10001e218
inline int32_t ans_quantize(double a1, double a2, double& e1, double& e2, int32_t x, int32_t step,
                            int32_t idx_lo, int32_t idx_hi) {
    const double pred = e1 * a1 + e2 * a2;
    const double xd = (double)x;
    int32_t idx = round_to_int32_cvtsd2si((xd - pred) / (double)step);
    const double err = xd - (double)(int32_t)((uint32_t)idx * (uint32_t)step);
    e2 = e1;
    e1 = err;
    if (step == 1) idx = x;
    if (idx < idx_lo) idx = idx_lo;
    else if (idx > idx_hi) idx = idx_hi;
    return idx;
}

std::vector<uint8_t> wrap_corr_block(const std::vector<uint8_t>& range_bytes) {
    std::vector<uint8_t> corr;
    corr.reserve(range_bytes.size() + 12);
    ofr_put32(corr, OFR_TAG_CORR);
    ofr_put32(corr, 4u + (uint32_t)range_bytes.size());
    ofr_put32(corr, ofr_crc32(range_bytes.data(), range_bytes.size()));
    corr.insert(corr.end(), range_bytes.begin(), range_bytes.end());
    return corr;
}

void quantize_and_predict(const OFR_Block& blk, const OFR_EncodeParams& ep, uint32_t wp, bool ans,
                          const ChannelAnalysis analysis[2], const std::vector<int32_t> sched[2],
                          std::vector<int32_t>& res, OFR_RangeEncoder* corr_enc, int32_t* recon_out) {
    const double damping = (double)(ep.pred_weight - 1) / (double)ep.pred_weight;
    const int order = ofr_lpc_max_order(ep, blk.channels);
    const int interval = ofr_lpc_interval(ep, blk.channels);
    res.resize((size_t)blk.frames * (size_t)blk.channels);

    const uint32_t half = 1u << (blk.bps - 1);
    const int32_t clamp_mn = (int32_t)(0u - half);
    const int32_t clamp_mx = (int32_t)(half - 1u);
    const bool wide = clamp_mn < -0x800000 || clamp_mx >= 0x800000;

    const uint32_t dhalf = 1u << (blk.data_bits - 1);
    const int32_t idx_lo = (int32_t)(0u - dhalf);
    const int32_t idx_hi = (int32_t)(dhalf - 1u);

    OFR_ModelContext corr_ctx;
    OFR_DualStreamCorrPred corr_pred[2];
    if (corr_enc && ans) {
        corr_ctx.init(16u, 0x8000u);
        for (int c = 0; c < blk.channels; c++) corr_pred[c].init(wp);
    }

    auto emit_corr = [&](int c, int32_t step, int32_t idx, int32_t corr) {
        if (!corr_enc) return;
        if (ans) encode_corr_predicted(*corr_enc, corr_ctx, corr_pred[c], step, corr);
        else encode_corr_uniform(*corr_enc, step, idx, corr);
    };

    if (blk.channels == 1) {
        OFR_Predictor pd;
        pd.init(order, interval, damping);
        size_t sidx = 0;
        int32_t step = sched[0].empty() ? 1 : sched[0][0];
        double a1 = 0.0, a2 = 0.0, e1 = 0.0, e2 = 0.0;
        for (uint32_t f = 0; f < blk.frames; f++) {
            if (f % wp == 0 && sidx < sched[0].size()) {
                step = sched[0][sidx];
                if (ans) { a1 = analysis[0].a1[sidx]; a2 = analysis[0].a2[sidx]; }
                sidx++;
            }
            const int32_t x = blk.samples[f];
            const int32_t idx = ans ? ans_quantize(a1, a2, e1, e2, x, step, idx_lo, idx_hi)
                                    : ((step == 1) ? x : round_to_int32_cvtsd2si((double)x / (double)step));
            const int32_t pred_idx = round_to_int32_cvtsd2si(pd.predict() / (double)step);
            res[f] = ofr_wrap_add(idx, (int32_t)(0u - (uint32_t)pred_idx), blk.sh);
            const int32_t recon = (int32_t)((uint32_t)step * (uint32_t)idx);
            pd.update((double)recon);
            emit_corr(0, step, idx, (int32_t)((uint32_t)x - (uint32_t)recon));
            if (recon_out) recon_out[f] = post1_lossy_sample(recon, wide, blk.mult[0], blk.offset[0], clamp_mn, clamp_mx);
        }
        return;
    }

    auto pd = std::make_unique<OFR_PredictorStereo_Inner>();
    pd->init(damping, order, order - ofr_lpc_right_order(ep, 2), (uint32_t)interval);
    size_t sidx = 0;
    int32_t stepL = sched[0].empty() ? 1 : sched[0][0];
    int32_t stepR = sched[1].empty() ? 1 : sched[1][0];
    double a1L = 0.0, a2L = 0.0, e1L = 0.0, e2L = 0.0;
    double a1R = 0.0, a2R = 0.0, e1R = 0.0, e2R = 0.0;
    for (uint32_t f = 0; f < blk.frames; f++) {
        if (f % wp == 0 && sidx < sched[0].size()) {
            stepL = sched[0][sidx];
            stepR = sched[1][sidx];
            if (ans) {
                a1L = analysis[0].a1[sidx]; a2L = analysis[0].a2[sidx];
                a1R = analysis[1].a1[sidx]; a2R = analysis[1].a2[sidx];
            }
            sidx++;
        }
        const size_t i = (size_t)f * 2u;

        const int32_t xL = blk.samples[i];
        const int32_t idxL = ans ? ans_quantize(a1L, a2L, e1L, e2L, xL, stepL, idx_lo, idx_hi)
                                 : ((stepL == 1) ? xL : round_to_int32_cvtsd2si((double)xL / (double)stepL));
        const int32_t predL = round_to_int32_cvtsd2si(pd->predictLeft() / (double)stepL);
        res[i] = ofr_wrap_add(idxL, (int32_t)(0u - (uint32_t)predL), blk.sh);
        const int32_t reconL = (int32_t)((uint32_t)stepL * (uint32_t)idxL);
        pd->updateLeft((double)reconL);
        emit_corr(0, stepL, idxL, (int32_t)((uint32_t)xL - (uint32_t)reconL));

        const int32_t xR = blk.samples[i + 1];
        const int32_t idxR = ans ? ans_quantize(a1R, a2R, e1R, e2R, xR, stepR, idx_lo, idx_hi)
                                 : ((stepR == 1) ? xR : round_to_int32_cvtsd2si((double)xR / (double)stepR));
        const int32_t predR = round_to_int32_cvtsd2si(pd->predictRight() / (double)stepR);
        res[i + 1] = ofr_wrap_add(idxR, (int32_t)(0u - (uint32_t)predR), blk.sh);
        const int32_t reconR = (int32_t)((uint32_t)stepR * (uint32_t)idxR);
        pd->updateRight((double)reconR);
        emit_corr(1, stepR, idxR, (int32_t)((uint32_t)xR - (uint32_t)reconR));

        if (recon_out) {
            recon_out[i] = post1_lossy_sample(reconL, wide, blk.mult[0], blk.offset[0], clamp_mn, clamp_mx);
            recon_out[i + 1] = post1_lossy_sample(reconR, wide, blk.mult[1], blk.offset[1], clamp_mn, clamp_mx);
        }
    }
}

bool valid_dualstream_params(const OFR_DualStreamParams& p, int channels, uint32_t samplerate, int bps) {
    if (channels != 1 && channels != 2) return false;
    if (bps != 8 && bps != 16 && bps != 24 && bps != 32) return false;
    if (p.weight_param < 1 || p.weight_param > 4096) return false;
    if (p.ent < 1 || p.ent > 2) return false;
    if (p.pred_weight < 2 || p.pred_weight > 4096 || p.ent_weight < 2 || p.ent_weight > 4096) return false;
    if (!std::isfinite(p.bitrate_kbps) || p.bitrate_kbps < 0.0) return false;
    if (p.bitrate_kbps > 0.0) {
        if (samplerate == 0) return false;
    } else if (!std::isfinite(p.quality) || p.quality < 0.0 || p.quality > 100.0) {
        return false;
    }
    if (channels == 1) return p.mono_order >= 1 && p.mono_order <= OFR_MAX_ORDER && p.mono_interval >= 1 && p.mono_interval <= 0x10000;
    if (p.stereo_interval_idx < 0 || p.stereo_interval_idx > 6 || p.stereo_order_idx < 0 || p.stereo_order_idx > 30) return false;
    const int max_order = DAT_00326220[p.stereo_order_idx];
    const int right_order = DAT_00326200[p.stereo_order_idx];
    return max_order >= 1 && max_order <= OFR_MAX_ORDER && right_order <= max_order - right_order;
}

struct BlockPassResult {
    std::vector<uint8_t> comp;
    std::vector<uint8_t> corr;
    int32_t max_step = 1;
};

// encode one block at a given step-divisor `factor`, reusing precomputed stage-1 analysis and fitted LPC params
BlockPassResult encode_block_pass(const OFR_Block& blk, const OFR_EncodeParams& ep_base,
                                  const OFR_DualStreamParams& params, uint8_t sample_type,
                                  const ChannelAnalysis analysis[2], double factor, bool want_corr,
                                  int32_t* recon_out) {
    const int n_steps = blk.frames ? (int)((blk.frames + params.weight_param - 1u) / params.weight_param) : 0;
    std::vector<int32_t> sched[2];
    int32_t max_step = 1;
    for (int c = 0; c < blk.channels; c++) {
        max_step = std::max(max_step, build_schedule(analysis[c].rms, factor, n_steps, want_corr, sched[c]));
    }

    OFR_RangeEncoder corr_enc;
    corr_enc.cache = params.ans ? 0x11 : 0x10;   // version byte (first emitted byte has carry=0)

    std::vector<int32_t> res;
    quantize_and_predict(blk, ep_base, params.weight_param, params.ans, analysis, sched, res,
                         want_corr ? &corr_enc : nullptr, recon_out);

    OFR_EncodeParams ep = ep_base;
    if (params.tune) ofr_fit_entropy(blk, ep, res, false);

    OFR_RangeEncoder enc;
    ofr_write_post1(enc, blk);
    ofr_write_lpc(enc, ep, blk.channels);
    write_schedules(enc, params.weight_param, blk.channels, sched);
    ofr_encode_entropy(enc, ep, blk.channels, blk.data_bits, res);
    enc.flush();

    BlockPassResult out;
    out.comp = ofr_wrap_comp_block(blk.frames * (uint32_t)blk.channels, sample_type, blk.channels, 1, 4, ep.ent, enc.out);
    if (want_corr) {
        corr_enc.flush();
        out.corr = wrap_corr_block(corr_enc.out);
    }
    out.max_step = max_step;
    return out;
}

// center strictly positive or negative unit-stride channels via post=1 offset (matches ofs
// FUN_100001380/FUN_1000011f0), keeping 0 inside [mn, mx] so zero-padded margins stay silent
void center_dc(OFR_Block& blk) {
    if (blk.frames == 0) return;
    bool changed = false;
    for (int c = 0; c < blk.channels; c++) {
        if (blk.mult[c] == 1 && (blk.raw_mn[c] > 0 || blk.raw_mx[c] < 0)) {
            blk.offset[c] = (int32_t)(((int64_t)blk.raw_mn[c] + (int64_t)blk.raw_mx[c] + 1) / 2);
            blk.mn[c] = blk.coded(c, blk.raw_mn[c]);
            blk.mx[c] = blk.coded(c, blk.raw_mx[c]);
            changed = true;
        }
    }
    if (!changed) return;
    const size_t count = (size_t)blk.frames * (size_t)blk.channels;
    const size_t stride = (size_t)blk.channels;
    if (blk.scaled.empty()) {
        blk.scaled.resize(count);
        for (size_t i = 0; i < count; i++) blk.scaled[i] = blk.coded((int)(i % stride), blk.samples[i]);
        blk.samples = blk.scaled.data();
    } else {
        for (size_t i = 0; i < count; i++) {
            const int c = (int)(i % stride);
            if (blk.mult[c] == 1 && blk.offset[c] != 0) blk.scaled[i] = blk.coded(c, blk.scaled[i]);
        }
    }
    blk.data_bits = blk.channels == 2 ? ofr_bitlen(std::min(blk.mn[0], blk.mn[1]), std::max(blk.mx[0], blk.mx[1]))
                                      : ofr_bitlen(blk.mn[0], blk.mx[0]);
    blk.sh = (32 - blk.data_bits) & 0x1f;
}

} // namespace

bool ofr_encode_dualstream(const int32_t* samples, uint64_t frames, int channels, uint32_t samplerate, int bps,
                           const OFR_DualStreamParams& params, std::vector<uint8_t>& file,
                           std::vector<uint8_t>* correction, const std::vector<uint8_t>& head,
                           const std::vector<uint8_t>& tail, std::vector<int32_t>* reconstructed) {
    if (!valid_dualstream_params(params, channels, samplerate, bps)) return false;

    static constexpr uint8_t signed_type[] = {1, 3, 5, 7};
    const uint8_t sample_type = (uint8_t)(signed_type[bps / 8 - 1] - (params.unsigned_samples ? 1 : 0));

    const uint32_t limit = (1u << 30) / (uint32_t)channels;
    const uint32_t per_block = params.block_frames ? std::min(params.block_frames, limit)
                                                   : (DEFAULT_BLOCK_VALUES / (uint32_t)channels);
    const size_t block_count = frames ? (size_t)((frames + per_block - 1u) / per_block) : 1;
    const bool want_corr = correction != nullptr;
    const bool rate_ctrl = params.bitrate_kbps > 0.0;

    OFR_EncodeParams base_ep;
    base_ep.pred = 1;
    base_ep.ent = params.ent;
    base_ep.mono_order = params.mono_order;
    base_ep.mono_interval = params.mono_interval;
    base_ep.stereo_order_idx = params.stereo_order_idx;
    base_ep.stereo_interval_idx = params.stereo_interval_idx;
    base_ep.pred_weight = params.pred_weight;
    base_ep.ent_weight = params.ent_weight;

    std::vector<OFR_EncodedBlock> blocks(block_count);
    std::vector<std::vector<uint8_t>> corr_blocks(want_corr ? block_count : 0);
    if (reconstructed) reconstructed->assign((size_t)(frames * (uint64_t)channels), 0);

    if (!rate_ctrl) {
        // quality quantization and factor matching 0x1000337b4..0x1000337e4
        OFR_ScopedFpEnv fp_env;
        const double q = (double)round_to_int32_cvtsd2si(params.quality * 1000.0) / 1000.0;
        const double factor = std::exp2(q * 0.5);

        ofr_parallel_for(block_count, params.threads, [&](size_t bi) {
            const uint64_t first = (uint64_t)bi * per_block;
            const uint32_t n_frames = (uint32_t)std::min<uint64_t>(per_block, frames - first);
            OFR_Block blk(samples + first * (uint64_t)channels, n_frames, channels, bps);
            center_dc(blk);
            const OFR_EncodeParams ep = params.tune ? ofr_fit_predictors(blk, base_ep) : base_ep;

            ChannelAnalysis analysis[2];
            for (int c = 0; c < channels; c++)
                analyze_channel(samples, frames, first, blk, c, (int)params.weight_param, params.ans, analysis[c]);

            int32_t* recon_ptr = reconstructed ? (reconstructed->data() + first * (uint64_t)channels) : nullptr;
            BlockPassResult res = encode_block_pass(blk, ep, params, sample_type, analysis, factor, want_corr, recon_ptr);
            blocks[bi].comp = std::move(res.comp);
            if (want_corr) corr_blocks[bi] = std::move(res.corr);
        });
    } else {
        // sequential rate-control loop matching FUN_100034190 (0x100034b91..0x100034f42)
        OFR_ScopedFpEnv fp_env;
        const double target_bps = std::nearbyint(params.bitrate_kbps * 1000.0);
        double factor = std::exp2(BR_INIT_QUALITY * 0.5);
        uint64_t bytes_written = 25u + 8u + head.size();   // main OFR block + HEAD block before first COMP
        const double bits_per_sec_denom = 8.0 * (double)channels * (double)samplerate;

        for (size_t bi = 0; bi < block_count; bi++) {
            const uint64_t first = (uint64_t)bi * per_block;
            const uint32_t n_frames = (uint32_t)std::min<uint64_t>(per_block, frames - first);
            const uint64_t block_values = (uint64_t)n_frames * (uint64_t)channels;
            OFR_Block blk(samples + first * (uint64_t)channels, n_frames, channels, bps);
            center_dc(blk);
            const OFR_EncodeParams ep = params.tune ? ofr_fit_predictors(blk, base_ep) : base_ep;

            ChannelAnalysis analysis[2];
            for (int c = 0; c < channels; c++)
                analyze_channel(samples, frames, first, blk, c, (int)params.weight_param, params.ans, analysis[c]);

            int32_t* recon_ptr = reconstructed ? (reconstructed->data() + first * (uint64_t)channels) : nullptr;
            BlockPassResult pass;
            bool was_clamped_min = false;
            int retry = 0;
            const uint64_t values_incl = (first + n_frames) * (uint64_t)channels;

            for (;;) {
                pass = encode_block_pass(blk, ep, params, sample_type, analysis, factor, want_corr, recon_ptr);
                if (block_values == 0) break;

                const double cur_bps = ((double)pass.comp.size() * 8.0 / (double)block_values) *
                                       (double)channels * (double)samplerate;
                const double target_bytes_cum = (target_bps / bits_per_sec_denom) * (double)values_incl;
                const double budget_bytes = target_bytes_cum - (double)bytes_written;
                const double target_block_bps = std::max(
                    1000.0, (budget_bytes / (double)block_values) * 8.0 * (double)channels * (double)samplerate);

                if (target_block_bps > cur_bps && pass.max_step == 1) break;

                retry++;
                const double q = 2.0 * std::log(factor) * BR_LOG2E;
                const double diff = target_block_bps - cur_bps;
                const double disc = (BR_QUAD_A * q * q + BR_QUAD_C) + BR_QUAD_B * q + (BR_QUAD_K * diff / 1000.0);
                double q_new = (disc < 0.0) ? (q + (diff / 1000.0) / BR_LIN_B)
                                            : ((std::sqrt(disc) - BR_LIN_B) / BR_LIN_A);

                bool clamped = false;
                if (q_new < BR_MIN_QUALITY) {
                    clamped = true;
                    if (was_clamped_min) break;
                    q_new = BR_MIN_QUALITY;
                } else if (q_new > BR_MAX_QUALITY) {
                    q_new = BR_MAX_QUALITY;
                }
                factor = std::exp2(q_new * 0.5);

                if (std::abs(cur_bps) <= target_bps / 100.0) break;
                was_clamped_min = clamped;
                if (retry >= BR_MAX_RETRIES) break;
            }

            bytes_written += pass.comp.size();
            blocks[bi].comp = std::move(pass.comp);
            if (want_corr) corr_blocks[bi] = std::move(pass.corr);
        }
    }

    ofr_assemble_file(false, frames * (uint64_t)channels, sample_type, channels, samplerate, blocks, file, head, tail);
    if (want_corr) {
        size_t total_corr = 0;
        for (const auto& cb : corr_blocks) total_corr += cb.size();
        correction->clear();
        correction->reserve(total_corr);
        for (const auto& cb : corr_blocks) correction->insert(correction->end(), cb.begin(), cb.end());
    }
    return true;
}
