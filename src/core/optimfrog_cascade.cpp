// NLMS cascade of pred_type 2 and 3, one or two channels.
// the filters are float32 and their sums are not associative, so each one is a fixed chain of
// additions (FUN_0000f850, FUN_0000f980). what is free is running different filters side by side:
// up to LANES of them advance together, the weight updates of the previous sample included.
#include "../../include/optimfrog_decoder.h"
#include "../../include/ofr_simd.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace {
constexpr int GROUP = 8;                // taps per step of the reference's loops

// FUN_0000f850: the four sums are added in pairs, as doubles
double finish(const float* sum) { return ((double)sum[3] + (double)sum[2]) + ((double)sum[1] + (double)sum[0]); }

// weights += old window * step, then sums += new window * weights. the windows are one sample apart
template <int N>
void run_filters(const OFR_CascadeFilters::Pass& pass, const OFR_CascadeFilters::Taps* taps, float (*sums)[4]) {
    float* w[N];
    const float* h[N];
    f32x4 step[N], sum[N];
    for (int l = 0; l < N; l++) {
        const auto& lane = pass.lane[l];
        w[l] = taps[lane.taps].weights + lane.offset;
        h[l] = taps[lane.taps].window + lane.offset;
        step[l] = set4(taps[lane.taps].step);
        sum[l] = load4(sums[lane.sum]);
    }
    for (int i = 0; i < pass.count; i += GROUP) {
        for (int l = 0; l < N; l++) {
            const f32x4 a = load4(w[l] + i) + load4(h[l] + i - 1) * step[l];
            const f32x4 b = load4(w[l] + i + 4) + load4(h[l] + i + 3) * step[l];
            store4(w[l] + i, a);
            store4(w[l] + i + 4, b);
            sum[l] = load4(h[l] + i + 4) * b + (load4(h[l] + i) * a + sum[l]);
        }
    }
    for (int l = 0; l < N; l++) store4(sums[pass.lane[l].sum], sum[l]);
}

// the 4-tap special case: the reference's loop still reads 8, the last 4 weights being zero
void run_tiny(const OFR_CascadeFilters::Taps& t, float* sum) {
    for (int i = 0; i < 4; i++) t.weights[i] += t.window[i - 1] * t.step;
    for (int i = 0; i < 4; i++) sum[i] = t.window[i + 4] * 0.0f + (t.window[i] * t.weights[i] + sum[i]);
}
} // namespace

// FUN_0000ea10: sizes must fill whole 8-tap iterations, or be exactly the 4-tap special case
void OFR_CascadeFilters::check(const OFR_CascadeStage& s) {
    const bool aligned = ((s.size1 | s.size2) & 7) == 0 || (s.size1 == 4 && (s.size2 == 4 || s.size2 == 0));
    if (!aligned || s.size1 < 1 || std::max(s.size1 + 1, s.size2) >= 0x400)
        throw OFR_StreamError("invalid cascade stage size");
}

void OFR_CascadeFilters::init(int channel_count, const std::vector<OFR_CascadeStage>& sizes, double eps_) {
    channels = channel_count;
    stages = sizes;
    eps = eps_;
    keep = 0;
    size_t weight_count = 0;
    for (const OFR_CascadeStage& s : stages) {
        check(s);
        keep = std::max(keep, std::max(s.size1, s.size2) + 2);
        weight_count += (size_t)(s.size1 + s.size2);
    }
    weights.assign(weight_count * (size_t)channels, 0.0f);
    float* next = weights.data();
    for (size_t s = 0; s < stages.size(); s++) {
        tap_count[OWN][s] = stages[s].size1;
        tap_count[OTHER][s] = stages[s].size2;
    }
    for (int c = 0; c < channels; c++) {
        rings[c].assign(stages.size() * RING, 0.0f);
        head[c] = keep;
        for (size_t s = 0; s < stages.size(); s++) {
            energy[c][s] = 0.0;
            for (int side : {OWN, OTHER}) {
                taps[c][side][s] = Taps{next, nullptr, 0.0f};
                next += side == OWN ? stages[s].size1 : stages[s].size2;
            }
        }
    }

    // once both channels are updated, the next sample of the first one can be filtered, and so can
    // the part of the second one that only looks at its own past. the rest waits for the first
    std::vector<Chain> early, late;
    for (int s = 0; s < (int)stages.size(); s++) {
        const OFR_CascadeStage& st = stages[(size_t)s];
        if (st.size1 < GROUP) continue;
        for (int c = 0; c < channels; c++) {
            Chain own{{{index(c, OWN, s), st.size1}}, c * MAX_STAGES + s};
            const std::pair<int, int> other{index(c, OTHER, s), st.size2};
            if (c == 0 && st.size2 > 0) own.runs.push_back(other);
            if (c == 1 && st.size2 > 0) late.push_back(Chain{{other}, c * MAX_STAGES + s});
            early.push_back(own);
        }
    }
    passes[0] = plan(early);
    passes[1] = plan(late);
}

// longest first, a lane that runs out takes the next filter
std::vector<OFR_CascadeFilters::Pass> OFR_CascadeFilters::plan(std::vector<Chain> chains) {
    auto length = [](const Chain& c) { int n = 0; for (const auto& r : c.runs) n += r.second; return n; };
    std::stable_sort(chains.begin(), chains.end(), [&](const Chain& a, const Chain& b) { return length(a) > length(b); });

    struct Lane { Chain chain; size_t run = 0; int offset = 0; };
    std::vector<Lane> active;
    std::vector<Pass> out;
    size_t next = 0;
    for (;;) {
        while (active.size() < (size_t)LANES && next < chains.size()) active.push_back(Lane{chains[next++]});
        if (active.empty()) return out;
        Pass pass;
        pass.lanes = (int)active.size();
        pass.count = RING;
        for (size_t l = 0; l < active.size(); l++) {
            const Lane& a = active[l];
            const auto& run = a.chain.runs[a.run];
            pass.count = std::min(pass.count, run.second - a.offset);
            pass.lane[l] = {run.first, a.offset, a.chain.sum};
        }
        for (size_t l = active.size(); l-- > 0;) {
            Lane& a = active[l];
            a.offset += pass.count;
            if (a.offset < a.chain.runs[a.run].second) continue;
            a.offset = 0;
            if (++a.run == a.chain.runs.size()) active.erase(active.begin() + (std::ptrdiff_t)l);
        }
        out.push_back(pass);
    }
}

void OFR_CascadeFilters::run(const std::vector<Pass>& list) {
    const Taps* all = &taps[0][0][0];
    for (const Pass& p : list) {
        switch (p.lanes) {
            case 3: run_filters<3>(p, all, sums); break;
            case 2: run_filters<2>(p, all, sums); break;
            default: run_filters<1>(p, all, sums); break;
        }
    }
}

void OFR_CascadeFilters::predict(int channel, double* out) {
    const size_t count = stages.size();
    auto aim = [&](int c, int side) {
        const int source = side == OWN ? c : 1 - c;
        const float* newest = rings[source].data() + head[source];
        for (size_t s = 0; s < count; s++, newest += RING) taps[c][side][s].window = newest - tap_count[side][s];
    };
    if (channel == 0) {
        std::memset(sums, 0, sizeof(sums));
        for (int c = 0; c < channels; c++) aim(c, OWN);
        if (channels == 2) aim(0, OTHER);
        run(passes[0]);
    } else {
        aim(1, OTHER);
        run(passes[1]);
    }
    for (size_t s = 0; s < count; s++) {
        float* sum = sums[(size_t)channel * MAX_STAGES + s];
        if (stages[s].size1 < GROUP) {
            run_tiny(taps[channel][OWN][s], sum);
            if (stages[s].size2 > 0) run_tiny(taps[channel][OTHER][s], sum);
        }
        out[s] = finish(sum);
    }
}

// FUN_0000f8c0 mono, FUN_0000fa30 stereo. the weights themselves are updated by the next predict()
void OFR_CascadeFilters::update(int channel, const double* input, const double* error) {
    const int own = head[channel] - 1, other = channels == 2 ? head[1 - channel] - 1 : 0;
    for (size_t s = 0; s < stages.size(); s++) {
        const OFR_CascadeStage& st = stages[s];
        float* ring = &rings[channel][s * RING];
        const double in = (double)ring[own], out = (double)ring[own - st.size1];
        double e = in * in + (energy[channel][s] - out * out);
        if (channels == 2) {
            const float* side = &rings[1 - channel][s * RING];
            const double in2 = (double)side[other], out2 = (double)side[other - st.size2];
            e = in2 * in2 + (e - out2 * out2);
        }
        energy[channel][s] = e;
        const float step = (float)(((double)(float)error[s] * st.mu) / (e + eps));
        taps[channel][OWN][s].step = taps[channel][OTHER][s].step = step;
        ring[head[channel]] = (float)input[s];
    }
    if (++head[channel] == RING - GROUP) {
        for (size_t s = 0; s < stages.size(); s++) {
            float* ring = &rings[channel][s * RING];
            std::memmove(ring, ring + head[channel] - keep, (size_t)keep * sizeof(float));
        }
        head[channel] = keep;
    }
}

// ---- final combiner: least squares over the running sums of the stage outputs (FUN_00015890) ----

void OFR_CascadeCombiner::init(int stage_count, uint32_t window, uint32_t solve_interval, uint32_t solve_delay) {
    *this = OFR_CascadeCombiner();
    size = stage_count;
    decay = ((double)window - 1.0) / (double)window;
    interval = solve_interval;
    last_solve = solve_delay;
    coefs[0] = 1.0;
}

double OFR_CascadeCombiner::predict(const double* total) const {
    double sum = 0.0;
    for (int i = 0; i < size; i++) sum += total[size - i] * coefs[i];
    return sum;
}

void OFR_CascadeCombiner::update(double target, const double* total) {
    counter++;
    double x[MAX + 1] = {};
    for (int i = 0; i < size; i++) x[i] = total[size - i];
    const f64x2 d = set2(decay);
    for (int i = 0; i < size; i++) {
        // rounded up to pairs: what lands above the diagonal is never read
        for (int j = 0; j <= i; j += 2) store2(mat[i] + j, load2(x + j) * set2(x[i]) + load2(mat[i] + j) * d);
    }
    corr[0] = target * target + corr[0] * decay;
    for (int i = 0; i < size; i += 2) store2(corr + 1 + i, set2(target) * load2(x + i) + load2(corr + 1 + i) * d);
    if (interval + last_solve <= counter) {
        solve();
        last_solve = counter;
    }
}

void OFR_CascadeCombiner::solve() {
    std::fill(std::begin(coefs), std::end(coefs), 0.0);
    if (corr[0] < 0.5) {
        if (corr[0] != 0.0 && corr[0] < 9.31322574615478516e-10) {   // 2^-30
            std::memset(mat, 0, sizeof(mat));
            std::memset(corr, 0, sizeof(corr));
        }
        coefs[0] = 1.0;
        return;
    }
    double m[MAX][MAX];
    std::memcpy(m, mat, sizeof(m));
    std::copy(corr + 1, corr + 1 + size, coefs);
    if (ofr_solve_ldlt(&m[0][0], MAX, coefs, size)) return;

    // singular: the first stage whose sum matches the target exactly, or else the last stage's
    std::fill(std::begin(coefs), std::end(coefs), 0.0);
    int match = 0;
    while (match < size && corr[0] != corr[match + 1]) match++;
    coefs[match < size ? match : 0] = 1.0;
}

// ---- the two together ----

void OFR_Cascade::init(int channel_count, const std::vector<OFR_CascadeStage>& stages, double eps, double decay,
                       uint32_t window, uint32_t solve_interval, uint32_t solve_delay) {
    filters.init(channel_count, stages, eps);
    size = (int)stages.size();
    bias_decay = decay;
    for (Channel& c : channel) {
        c.bias = 0.0;
        c.combiner.init(size, window, solve_interval, solve_delay);
    }
}

int OFR_Cascade::predict(int ch) {
    Channel& c = channel[ch];
    filters.predict(ch, c.output);
    c.total[0] = 0.0;
    for (int s = 0; s < size; s++) c.total[s + 1] = c.output[s] + c.total[s];
    return round_to_int32_cvtsd2si(c.combiner.predict(c.total) + c.bias);
}

void OFR_Cascade::update(int ch, double actual) {
    Channel& c = channel[ch];
    double error[OFR_CascadeFilters::MAX_STAGES + 1];
    error[0] = actual - c.bias;
    c.bias = actual * bias_decay;
    for (int s = 0; s < size; s++) error[s + 1] = error[s] - c.output[s];
    filters.update(ch, error, error + 1);
    c.combiner.update(error[0], c.total);
}
