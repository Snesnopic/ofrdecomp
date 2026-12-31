// pred_type=3: dual predictor, standard LPC plus cascade NLMS (presets 4-10).
// pred_type=2: the cascade alone, no LPC and no schedule.
// the cascade itself is in optimfrog_cascade.cpp, see doc/pred3_analysis.md.

#include "../../include/optimfrog_decoder.h"
#include "../../include/optimfrog_tables.h"
#include <algorithm>
#include <cmath>
#include <initializer_list>

// --- adaptive 2-symbol Markov context for the segment schedule (FUN_0000fb90 family) ---
namespace {
struct SchedCtx {
    std::vector<uint32_t> freqs;
    uint32_t num_symbols, total_freq, limit, num_nodes;
};
static uint32_t sched_rebuild(std::vector<uint32_t>& f, uint32_t node, uint32_t nn) {
    if (node < nn) {
        uint32_t l = sched_rebuild(f, node * 2, nn);
        uint32_t r = sched_rebuild(f, node * 2 + 1, nn);
        f[node] = l;
        return l + r;
    }
    return f[node];
}
static void sched_init(SchedCtx& c, uint32_t num_symbols, uint32_t limit) {
    c.num_symbols = num_symbols;
    uint32_t nn = 1; while (nn < num_symbols) nn <<= 1;
    c.num_nodes = nn; c.limit = limit;
    c.freqs.assign(nn * 2, 0u);
    for (uint32_t i = 0; i < num_symbols; ++i) c.freqs[nn + i] = 1u;
    c.total_freq = num_symbols;
    sched_rebuild(c.freqs, 1, nn);
}
static void sched_halve(SchedCtx& c) {
    c.total_freq = 0;
    for (uint32_t i = 0; i < c.num_symbols; ++i) {
        uint32_t& f = c.freqs[c.num_nodes + i];
        f = ((f - 1u) >> 1) + 1u;
        c.total_freq += f;
    }
    sched_rebuild(c.freqs, 1, c.num_nodes);
}
static uint32_t sched_decode(SchedCtx& c, OFR_RangeCoder* rc) {
    rc->normalize();
    uint32_t step = rc->range / c.total_freq;
    uint32_t v = rc->value / step;
    uint32_t bound = (v < c.total_freq) ? v : c.total_freq - 1u;
    auto& f = c.freqs;
    uint32_t node = 1, acc = 0;
    do {
        uint32_t nv = f[node];
        uint32_t s = nv + acc;
        uint32_t child;
        if (bound < s) { f[node] = nv + 2u; child = node; }
        else { child = node + 1u; acc = s; }
        node = node + child;
    } while (node < c.num_nodes);
    uint32_t leaf = f[node];
    uint32_t accstep = step * acc;
    rc->value -= accstep;
    if (acc + leaf < c.total_freq) rc->range = step * leaf;
    else rc->range -= accstep;
    f[node] += 2u;
    c.total_freq += 2u;
    if (c.limit <= c.total_freq) sched_halve(c);
    return node - c.num_nodes;
}
} // namespace

// cascade stage sizes (DAT_21ea2)
static const int cascade_order_tbl[31] = {512, 256, 128, 64, 128, 64, 32, 16};
static const int cascade_size2_tbl[31] = {128, 64, 32, 16};

static bool read_flag(OFR_RangeCoder* rc) {
    rc->normalize();
    const uint32_t half = rc->range >> 1;
    if (rc->value < half) { rc->range = half; return false; }
    rc->value -= half;
    rc->range -= half;
    return true;
}

// everything after the LPC parameters, common to pred_type=2 and 3 (FUN_0000a3b0, FUN_0000b1b0)
static void read_cascade(OFR_RangeCoder* rc, OFR_Cascade& cascade, int channels, std::initializer_list<int> limits) {
    const int n_stages = (int)rc->read_uniform_bits(3) + 1;
    const double decay = read_flag(rc) ? (double)rc->read_uniform_bits(10) * (1.0 / 1024.0) : 1.0;
    const uint32_t fw = rc->read_uniform_bits(12);
    const uint32_t window = (fw == 0xfff) ? (rc->read_uniform_bits(16) + 0x1001) : (fw + 2);
    const uint32_t solve_interval = 1u << rc->read_uniform_bits(3);
    const uint32_t solve_delay = read_flag(rc) ? rc->read_uniform_bits(16) : 0x40;

    std::vector<OFR_CascadeStage> stages((size_t)n_stages);
    for (OFR_CascadeStage& s : stages) {
        const uint32_t o5 = rc->read_uniform_bits(5);
        if (o5 == 0x1f) {
            s.size1 = (int)rc->read_uniform_bits(8) * 4 + 4;
            if (channels == 2) s.size2 = (int)rc->read_uniform_bits(8) * 4;
        } else {
            s.size1 = cascade_order_tbl[o5];
            if (channels == 2) s.size2 = cascade_size2_tbl[o5];
        }
        s.mu = (double)(int)rc->read_uniform_bits(10) / 1000.0;
    }
    double eps = 1.0;
    for (int v : limits) eps = std::max(eps, (double)std::abs((int64_t)v));
    cascade.init(channels, stages, eps, decay, window, solve_interval, solve_delay);
}

// the LPC solves at the end of a segment, for the next one: no need to when that uses the cascade
static bool next_is_cascade(const std::vector<uint8_t>& schedule, uint32_t next) {
    return next >= schedule.size() || schedule[next] != 0;
}

static int reconstruct(int prediction, int residual, int mn, int mx, int sh) {
    const int out = ofr_wrap_add(std::max(mn, std::min(prediction, mx)), residual, sh);
    if (out < mn || out > mx) throw OFR_StreamError("reconstructed sample out of range");
    return out;
}

void OFR_PredictorCascadeMono::init(OFR_RangeCoder* rc, int mn, int mx, int dbits, int total) {
    main_lpc.init(rc);
    init_cascade_only(rc, mn, mx, dbits);
    cascade_only = false;
    seg_len = main_lpc.update_interval;

    // the entropy-coded schedule, one entry per segment
    const int first = std::min(main_lpc.order + 1, total);
    const int nseg = std::max((total + (~first) + seg_len) / seg_len, 0);
    schedule.clear();
    schedule.reserve((size_t)std::min(nseg + 2, 1 << 16));
    SchedCtx sctx[2];
    sched_init(sctx[0], 2, 0x8000);
    sched_init(sctx[1], 2, 0x8000);
    uint32_t prev = 0;
    for (int i = 0; i <= nseg; ++i) {   // N+1 symbols in all
        prev = sched_decode(sctx[prev], rc);
        schedule.push_back((uint8_t)prev);
    }
    schedule.push_back(1);  // sentinel

    cc_count = first;
    cc_mode = schedule[0];
    sched_idx = 1;
    main_lpc.skip_solve = next_is_cascade(schedule, sched_idx);
}

void OFR_PredictorCascadeMono::init_cascade_only(OFR_RangeCoder* rc, int mn, int mx, int dbits) {
    min_val = mn; max_val = mx; shift = (32 - dbits) & 0x1f;
    cascade_only = true;
    read_cascade(rc, cascade, 1, {mn, mx});
}

void OFR_PredictorCascadeMono::decode(int32_t* dest, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i) {
        const int cascaded = cascade.predict(0);
        const bool use_lpc = !cascade_only && cc_mode == 0;
        const int out = reconstruct(use_lpc ? round_to_int32_cvtsd2si(main_lpc.predict()) : cascaded, dest[i], min_val, max_val, shift);
        dest[i] = out;
        cascade.update(0, (double)out);
        if (cascade_only) continue;
        main_lpc.update((double)out);
        if (--cc_count == 0) {
            cc_mode = schedule[sched_idx++];
            cc_count = seg_len;
            main_lpc.skip_solve = next_is_cascade(schedule, sched_idx);
        }
    }
}

void OFR_PredictorCascadeStereo::init(OFR_RangeCoder* rc, int Lmn, int Lmx, int Rmn, int Rmx, int dbits, int total) {
    OFR_StereoLpcParams p;
    p.read(rc);
    main.init(((double)p.weight_param - 1.0) / (double)p.weight_param, p.max_order, p.max_order - p.right_order, p.update_interval);
    init_cascade_only(rc, Lmn, Lmx, Rmn, Rmx, dbits);
    cascade_only = false;
    seg_len = (int)p.update_interval;

    const int frames = total / 2;
    const int first = std::min(p.max_order - p.right_order + 1, frames);
    const int nseg = std::max((frames + (~first) + seg_len) / seg_len, 0);
    schedL.clear();
    schedR.clear();
    SchedCtx cl[2], cr[2];
    for (SchedCtx* c : {&cl[0], &cl[1], &cr[0], &cr[1]}) sched_init(*c, 2, 0x8000);
    uint32_t pL = 0, pR = 0;
    for (int i = 0; i <= nseg; ++i) {
        pL = sched_decode(cl[pL], rc); schedL.push_back((uint8_t)pL);
        pR = sched_decode(cr[pR], rc); schedR.push_back((uint8_t)pR);
    }
    schedL.push_back(1); schedR.push_back(1);

    cc_count = first;
    mode_L = schedL[0];
    mode_R = schedR[0];
    sched_idx = 1;
    main.m_skip_solve_left = next_is_cascade(schedL, sched_idx);
    main.m_skip_solve_right = next_is_cascade(schedR, sched_idx);
}

void OFR_PredictorCascadeStereo::init_cascade_only(OFR_RangeCoder* rc, int Lmn, int Lmx, int Rmn, int Rmx, int dbits) {
    min_L = Lmn; max_L = Lmx; min_R = Rmn; max_R = Rmx; shift = (32 - dbits) & 0x1f;
    cascade_only = true;
    read_cascade(rc, cascade, 2, {Lmn, Lmx, Rmn, Rmx});
}

void OFR_PredictorCascadeStereo::decode(int32_t* dest, uint32_t count) {
    for (uint32_t i = 0; i < count; i += 2) {
        int p = cascade.predict(0);
        if (!cascade_only && mode_L == 0) p = round_to_int32_cvtsd2si(main.predictLeft());
        const int l = dest[i] = reconstruct(p, dest[i], min_L, max_L, shift);
        cascade.update(0, (double)l);
        if (!cascade_only) main.updateLeft((double)l);

        p = cascade.predict(1);
        if (!cascade_only && mode_R == 0) p = round_to_int32_cvtsd2si(main.predictRight());
        const int r = dest[i + 1] = reconstruct(p, dest[i + 1], min_R, max_R, shift);
        cascade.update(1, (double)r);
        if (cascade_only) continue;
        main.updateRight((double)r);
        if (--cc_count == 0) {
            mode_L = schedL[sched_idx];
            mode_R = schedR[sched_idx++];
            cc_count = seg_len;
            main.m_skip_solve_left = next_is_cascade(schedL, sched_idx);
            main.m_skip_solve_right = next_is_cascade(schedR, sched_idx);
        }
    }
}
