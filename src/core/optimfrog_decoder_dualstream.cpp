// DualStream (.ofs) pred_type=4 decoder: adaptive quantized-domain DPCM on top of the pred=1
// LPC layers, with per-block quantization-step schedules and optional .ofc correction decoding
// (mode 0x10 direct uniform residual, mode 0x11 2-tap predicted residual for --ans).
#include "../../include/optimfrog_decoder.h"
#include <cmath>
#include <cstring>

namespace {

// one schedule entry: a zigzag coded delta against the linear extrapolation of the last two
struct StepDecoder {
    int32_t prev2 = 1, prev1 = 1;
    int32_t next(OFR_RangeCoder* rc, OFR_ModelContext& ctx) {
        uint32_t sym = rc->decode_symbol(ctx);
        uint32_t width = (sym == 0) ? 1u : sym;
        uint32_t extra = rc->read_uniform_split(width);
        uint32_t raw = (sym == 0) ? extra : ((1u << sym) + extra);
        uint32_t delta = (raw >> 1) ^ (0u - (raw & 1u));
        int32_t v = (int32_t)((uint32_t)prev1 * 2u - (uint32_t)prev2 + delta);
        prev2 = prev1;
        prev1 = v;
        return v;
    }
};

// schedule index plus residual, wrapped to the data width, back to a sample
inline int32_t dequantize(double predicted, int32_t step, int32_t residual, int shift, int32_t& wrapped_out) {
    uint32_t idx = (uint32_t)round_to_int32_cvtsd2si(predicted / (double)step) + (uint32_t)residual;
    int32_t wrapped = shl_wrap((int32_t)idx, shift) >> shift;
    wrapped_out = wrapped;
    return (int32_t)((uint32_t)step * (uint32_t)wrapped);
}

// mode 0x10: uniform quantization error, accounting for round-to-nearest-even ties on even steps
inline int32_t decode_corr_uniform(OFR_RangeCoder* rc, int32_t step, int32_t wrapped_idx) {
    if (step < 1) throw OFR_StreamError("invalid DualStream step");
    if (step & 1) {
        if (step == 1) return 0;
        return (int32_t)rc->decode_uniform((uint32_t)step) - (step >> 1);
    }
    if ((wrapped_idx & 1) == 0) {
        return (int32_t)rc->decode_uniform((uint32_t)step + 1u) - (step >> 1);
    }
    if (step < 4) return 0;
    return (int32_t)rc->decode_uniform((uint32_t)step - 1u) + 1 - (step >> 1);
}

// mode 0x11: 2-tap predicted residual with 16-symbol quotient + uniform remainder mod (step | 1)
inline int32_t decode_corr_predicted(OFR_RangeCoder* rc, OFR_ModelContext& ctx, OFR_DualStreamCorrPred& pred_state,
                                     int32_t step) {
    if (step < 1) throw OFR_StreamError("invalid DualStream step");
    int32_t pred = pred_state.predict_and_advance();
    int32_t corr = 0;
    if (step != 1) {
        uint32_t m = (uint32_t)step | 1u;
        uint32_t q = rc->decode_symbol(ctx);
        if (q >= 15u) {
            uint32_t k = rc->read_uniform_bits(5);
            uint32_t base = (k == 0) ? 0u : (1u << k);
            uint32_t extra = rc->read_uniform_split(k == 0 ? 1u : k);
            q = q + base + extra;
        }
        uint32_t r = rc->decode_uniform(m);
        uint32_t raw = q * m + r;
        uint32_t delta = (raw >> 1) ^ (0u - (raw & 1u));
        corr = (int32_t)(delta + (uint32_t)pred);
    }
    pred_state.update(corr);
    return corr;
}

} // namespace

void OFR_DualStreamCorrPred::init(uint32_t solve_interval) {
    counter = 0;
    last_solve = solve_interval;
    interval = solve_interval;
    decay = 383.0 / 384.0;
    std::memset(mat, 0, sizeof(mat));
    std::memset(v, 0, sizeof(v));
    coefs[0] = 1.0;
    coefs[1] = 0.0;
    std::memset(ring, 0, sizeof(ring));
    ring_pos = 2;
}

int32_t OFR_DualStreamCorrPred::predict_and_advance() {
    ring_pos++;
    if (ring_pos == 128) {
        ring[0] = ring[126];
        ring[1] = ring[127];
        ring_pos = 2;
    }
    ring[ring_pos] = 0.0;
    double sum = 0.0;
    sum += ring[ring_pos - 1] * coefs[0];
    sum += ring[ring_pos - 2] * coefs[1];
    return round_to_int32_cvtsd2si(sum);
}

void OFR_DualStreamCorrPred::solve() {
    if (v[0] < 0.5) {
        if (v[0] != 0.0 && v[0] < 9.31322574615478515625e-10) {
            std::memset(mat, 0, sizeof(mat));
            std::memset(v, 0, sizeof(v));
        }
        coefs[0] = 1.0;
        coefs[1] = 0.0;
        return;
    }

    // 2x2 LDLT solve (FUN_100029d70 / FUN_10002a020)
    const double thr = 7.62939453125e-06;
    double d0 = mat[0][0];
    bool ok = std::abs(d0) >= thr;
    double r0 = v[1], r1 = v[2];
    if (ok) {
        double l10 = mat[1][0] / d0;
        double d1 = mat[1][1] - (l10 * l10) * d0;
        if (std::abs(d1) >= thr) {
            r1 -= l10 * r0;
            r1 /= d1;
            r0 = r0 / d0 - l10 * r1;
            coefs[0] = r0;
            coefs[1] = r1;
            return;
        }
    }

    coefs[0] = 0.0;
    coefs[1] = 0.0;
    if (v[0] == v[1]) coefs[0] = 1.0;
    else if (v[0] == v[2]) coefs[1] = 1.0;
    else coefs[0] = 1.0;
}

void OFR_DualStreamCorrPred::update(int32_t corr) {
    ring[ring_pos] = (double)corr;
    const double h0 = ring[ring_pos];
    const double h1 = ring[ring_pos - 1];
    const double h2 = ring[ring_pos - 2];

    counter++;
    mat[0][0] = h1 * h1 + mat[0][0] * decay;
    mat[1][0] = h1 * h2 + mat[1][0] * decay;
    mat[1][1] = h2 * h2 + mat[1][1] * decay;
    v[0] = h0 * h0 + v[0] * decay;
    v[1] = h0 * h1 + v[1] * decay;
    v[2] = h0 * h2 + v[2] * decay;

    if (counter >= (uint32_t)(last_solve + interval)) {
        solve();
        last_solve = counter;
    }
}

void OFR_PredictorDualStreamMono::init(OFR_RangeCoder* rc, int dbits, uint32_t total,
                                       OFR_RangeCoder* corr, bool pred_mode) {
    shift = 32 - dbits;
    main_lpc.init(rc);

    uint32_t val = rc->decode_uniform(4096);
    weight_param = val + 1;
    uint64_t count = ((uint64_t)val + total) / weight_param;

    OFR_ModelContext ctx32;
    ctx32.init(32, 0x8000);

    step_schedule.clear();
    StepDecoder steps;
    for (uint64_t i = 0; i < count; i++) step_schedule.push_back(steps.next(rc, ctx32));

    step_idx = 0;
    current_step = step_schedule.empty() ? 1 : step_schedule[0];
    sample_counter = 0;

    corr_rc = corr;
    corr_pred_mode = pred_mode;
    if (corr_rc && corr_pred_mode) {
        corr_pred.init(weight_param);
        corr_ctx.init(16, 0x8000);
    }
}

void OFR_PredictorDualStreamMono::decode(int32_t* dest, uint32_t count) {
    for (uint32_t i = 0; i < count; i++) {
        if (sample_counter % weight_param == 0 && step_idx < step_schedule.size()) {
            current_step = step_schedule[step_idx++];
        }

        int32_t wrapped_idx = 0;
        int32_t reconstructed = dequantize(main_lpc.predict(), current_step, dest[i], shift, wrapped_idx);
        main_lpc.update((double)reconstructed);

        if (corr_rc) {
            int32_t corr = corr_pred_mode
                ? decode_corr_predicted(corr_rc, corr_ctx, corr_pred, current_step)
                : decode_corr_uniform(corr_rc, current_step, wrapped_idx);
            reconstructed = (int32_t)((uint32_t)reconstructed + (uint32_t)corr);
        }

        dest[i] = reconstructed;
        sample_counter++;
    }
}

void OFR_PredictorDualStreamStereo::init(OFR_RangeCoder* rc, int dbits, uint32_t total,
                                         OFR_RangeCoder* corr, bool pred_mode) {
    shift = 32 - dbits;

    OFR_StereoLpcParams lpc;
    lpc.read(rc);
    main.init(((double)lpc.weight_param - 1.0) / (double)lpc.weight_param, lpc.max_order,
              lpc.max_order - lpc.right_order, lpc.update_interval);

    uint32_t val = rc->decode_uniform(4096);
    weight_param = val + 1;
    uint64_t count = ((uint64_t)total / 2 + val) / weight_param;

    OFR_ModelContext ctx32;
    ctx32.init(32, 0x8000);

    step_schedule_L.clear();
    step_schedule_R.clear();
    StepDecoder steps_L, steps_R;
    for (uint64_t i = 0; i < count; i++) {
        step_schedule_L.push_back(steps_L.next(rc, ctx32));
        step_schedule_R.push_back(steps_R.next(rc, ctx32));
    }

    step_idx = 0;
    current_step_L = step_schedule_L.empty() ? 1 : step_schedule_L[0];
    current_step_R = step_schedule_R.empty() ? 1 : step_schedule_R[0];
    sample_counter = 0;

    corr_rc = corr;
    corr_pred_mode = pred_mode;
    if (corr_rc && corr_pred_mode) {
        corr_pred_L.init(weight_param);
        corr_pred_R.init(weight_param);
        corr_ctx.init(16, 0x8000);
    }
}

void OFR_PredictorDualStreamStereo::decode(int32_t* dest, uint32_t count) {
    for (uint32_t i = 0; i < count; i += 2) {
        if (sample_counter % weight_param == 0 && step_idx < step_schedule_L.size()) {
            current_step_L = step_schedule_L[step_idx];
            current_step_R = step_schedule_R[step_idx];
            step_idx++;
        }

        int32_t wrapped_L = 0;
        int32_t reconL = dequantize(main.predictLeft(), current_step_L, dest[i], shift, wrapped_L);
        main.updateLeft((double)reconL);
        if (corr_rc) {
            int32_t corrL = corr_pred_mode
                ? decode_corr_predicted(corr_rc, corr_ctx, corr_pred_L, current_step_L)
                : decode_corr_uniform(corr_rc, current_step_L, wrapped_L);
            reconL = (int32_t)((uint32_t)reconL + (uint32_t)corrL);
        }
        dest[i] = reconL;

        int32_t wrapped_R = 0;
        int32_t reconR = dequantize(main.predictRight(), current_step_R, dest[i + 1], shift, wrapped_R);
        main.updateRight((double)reconR);
        if (corr_rc) {
            int32_t corrR = corr_pred_mode
                ? decode_corr_predicted(corr_rc, corr_ctx, corr_pred_R, current_step_R)
                : decode_corr_uniform(corr_rc, current_step_R, wrapped_R);
            reconR = (int32_t)((uint32_t)reconR + (uint32_t)corrR);
        }
        dest[i + 1] = reconR;

        sample_counter++;
    }
}
