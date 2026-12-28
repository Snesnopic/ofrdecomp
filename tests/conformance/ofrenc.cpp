// test-only encoder: raw PCM in, every parameter exposed through OFR_* environment variables
#include "../../include/optimfrog_encoder.h"
#include "../../include/optimfrog_tables.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <exception>
#include <string>
#include <type_traits>
#include <vector>

static OFR_EncodeParams params_from_env() {
    OFR_EncodeParams p;
    if (const char* pr = getenv("OFR_PRESET")) {
        int level = (strcmp(pr, "max") == 0) ? OFR_PRESET_MAX : std::min(atoi(pr), 10);
        p = ofr_preset_params(level);
    }
    auto env_int = [](const char* name, auto& field) {
        if (const char* v = getenv(name)) field = (std::remove_reference_t<decltype(field)>)atoi(v);
    };
    auto env_bool = [](const char* name, bool& field) {
        if (const char* v = getenv(name)) field = strcmp(v, "0") != 0;
    };
    env_int("OFR_PRED", p.pred);
    env_int("OFR_ENT", p.ent);
    env_int("OFR_ORDER", p.mono_order);
    env_int("OFR_INTERVAL", p.mono_interval);
    env_int("OFR_ODIDX", p.stereo_order_idx);
    env_int("OFR_IVIDX", p.stereo_interval_idx);
    env_int("OFR_WPRED", p.pred_weight);
    env_int("OFR_WENT", p.ent_weight);
    env_int("OFR_CASCADE", p.cascade);
    env_int("OFR_MU", p.cascade_mu);
    env_int("OFR_MUREST", p.cascade_mu_rest);
    env_int("OFR_BLOCK", p.block_frames);
    env_int("OFR_THREADS", p.threads);
    env_bool("OFR_TUNE", p.tune);
    env_bool("OFR_BEST", p.search);
    env_bool("OFR_REMAP", p.remap);
    return p;
}

static bool read_file(const char* path, std::vector<uint8_t>& data) {
    FILE* f = fopen(path, "rb");
    if (!f) return false;
    data.clear();
    std::vector<uint8_t> chunk(1u << 20);
    size_t got;
    while ((got = fread(chunk.data(), 1, chunk.size(), f)) > 0) data.insert(data.end(), chunk.begin(), chunk.begin() + (std::ptrdiff_t)got);
    bool ok = ferror(f) == 0;
    fclose(f);
    return ok;
}

static int dump_dualstream(const char* path) {
    std::vector<uint8_t> data;
    if (!read_file(path, data)) { perror("in"); return 1; }
    auto u32 = [&](size_t off) -> uint32_t {
        return (uint32_t)data[off] | ((uint32_t)data[off + 1] << 8) |
               ((uint32_t)data[off + 2] << 16) | ((uint32_t)data[off + 3] << 24);
    };
    if (data.size() < 25 || (u32(0) != OFR_TAG_OFR && u32(0) != OFR_TAG_OFRX)) {
        fprintf(stderr, "not an OFR/OFS file\n");
        return 1;
    }
    uint32_t main_sz = u32(4);
    size_t pos = 8 + main_sz;
    if (pos + 8 > data.size() || u32(pos) != OFR_TAG_HEAD) {
        fprintf(stderr, "missing HEAD block\n");
        return 1;
    }
    pos += 8 + u32(pos + 4);

    auto read_step = [](OFR_RangeCoder& rc, OFR_ModelContext& ctx, int32_t& p2, int32_t& p1) -> int32_t {
        uint32_t sym = rc.decode_symbol(ctx);
        uint32_t width = (sym == 0) ? 1u : sym;
        uint32_t extra = rc.read_uniform_split(width);
        uint32_t raw = (sym == 0) ? extra : ((1u << sym) + extra);
        uint32_t delta = (raw >> 1) ^ (0u - (raw & 1u));
        int32_t v = (int32_t)((uint32_t)p1 * 2u - (uint32_t)p2 + delta);
        p2 = p1;
        p1 = v;
        return v;
    };

    int blk = 0;
    while (pos + 8 <= data.size()) {
        uint32_t tag = u32(pos), sz = u32(pos + 4);
        pos += 8;
        if (pos + sz > data.size()) break;
        if (tag == OFR_TAG_COMP && sz >= 13) {
            const uint8_t* p = data.data() + pos + 4;
            const size_t plen = sz - 4;
            uint32_t values = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
            uint8_t stype = p[4];
            int ch = (int)p[5] + 1;
            uint32_t res = (uint32_t)p[6] | ((uint32_t)p[7] << 8);
            uint32_t post_type = res & 0x3fu;
            uint32_t pred_type = (res >> 6) & 0x1fu;
            uint32_t ent_type = (res >> 11) & 0x1fu;
            int bps = ofr_sample_bits(stype);
            if (pred_type == 4) {
                OFR_RangeCoder rc;
                rc.init(p + 9, plen - 9, nullptr, OFR_RangeCoder::MAX_OVERRUN);
                OFR_PostProcessor post;
                if (post_type == 2) post.init2(&rc, (uint32_t)ch, (uint32_t)bps);
                else post.init(&rc, (uint32_t)bps, (uint32_t)ch, true);

                int pred_weight = 0, max_order = 0, right_order = 0, interval = 0;
                if (ch == 2) {
                    OFR_StereoLpcParams lpc;
                    lpc.read(&rc);
                    pred_weight = lpc.weight_param;
                    max_order = lpc.max_order;
                    right_order = lpc.right_order;
                    interval = (int)lpc.update_interval;
                } else {
                    uint32_t w = rc.read_uniform_bits(12);
                    pred_weight = (w == 0xfffu) ? (int)rc.read_uniform_split(16) + 0x1001 : (int)w + 2;
                    uint32_t iv = rc.read_uniform_bits(3);
                    interval = (iv == 7) ? (int)rc.read_uniform_split(16) + 1 : DAT_00326238[iv];
                    uint32_t od = rc.read_uniform_bits(5);
                    max_order = (od != 31) ? DAT_00326220[od] : (int)rc.read_uniform_bits(8) + 1;
                }

                uint32_t wval = rc.decode_uniform(4096);
                uint32_t weight_param = wval + 1;
                uint64_t frames = values / (uint32_t)ch;
                uint64_t count = (frames + wval) / weight_param;

                OFR_ModelContext ctx32;
                ctx32.init(32, 0x8000);
                std::vector<int32_t> sL, sR;
                sL.reserve((size_t)count);
                if (ch == 2) sR.reserve((size_t)count);
                int32_t l2 = 1, l1 = 1, r2 = 1, r1 = 1;
                for (uint64_t i = 0; i < count; i++) {
                    sL.push_back(read_step(rc, ctx32, l2, l1));
                    if (ch == 2) sR.push_back(read_step(rc, ctx32, r2, r1));
                }

                int ent_weight = 0;
                if (ent_type == 1 || ent_type == 2) {
                    uint32_t ew = rc.read_uniform_bits(12);
                    ent_weight = (ew == 0xfffu) ? (int)rc.read_uniform_split(16) + 0x1001 : (int)ew + 2;
                }

                printf("block %d bytes=%u values=%u frames=%llu ch=%d bps=%d post=%u pred=%u ent=%u "
                       "order=%d right=%d interval=%d pred_weight=%d ent_weight=%d weight_param=%u steps=%llu",
                       blk, sz + 8, values, (unsigned long long)frames, ch, bps, post_type, pred_type, ent_type,
                       max_order, right_order, interval, pred_weight, ent_weight, weight_param,
                       (unsigned long long)count);
                if (post_type == 1) {
                    printf(" multL=%d offL=%d", post.mult_L, post.offset_L);
                    if (ch == 2) printf(" multR=%d offR=%d", post.mult_R, post.offset_R);
                }
                printf("\n");
                printf("  L:");
                for (int32_t s : sL) printf(" %d", s);
                printf("\n");
                if (ch == 2) {
                    printf("  R:");
                    for (int32_t s : sR) printf(" %d", s);
                    printf("\n");
                }
            }
            blk++;
        }
        pos += sz;
    }
    return 0;
}

static OFR_DualStreamParams ds_params_from_env() {
    OFR_DualStreamParams p;
    auto env_int = [](const char* name, auto& field) {
        if (const char* v = getenv(name)) field = (std::remove_reference_t<decltype(field)>)atoi(v);
    };
    auto env_double = [](const char* name, double& field) {
        if (const char* v = getenv(name)) field = atof(v);
    };
    auto env_bool = [](const char* name, bool& field) {
        if (const char* v = getenv(name)) field = strcmp(v, "0") != 0;
    };
    env_double("OFR_QUALITY", p.quality);
    env_double("OFR_BITRATE", p.bitrate_kbps);
    env_bool("OFR_ANS", p.ans);
    env_int("OFR_WPARAM", p.weight_param);
    env_int("OFR_ORDER", p.mono_order);
    env_int("OFR_INTERVAL", p.mono_interval);
    env_int("OFR_ODIDX", p.stereo_order_idx);
    env_int("OFR_IVIDX", p.stereo_interval_idx);
    env_int("OFR_WPRED", p.pred_weight);
    env_int("OFR_ENT", p.ent);
    env_int("OFR_WENT", p.ent_weight);
    env_int("OFR_BLOCK", p.block_frames);
    env_int("OFR_THREADS", p.threads);
    env_bool("OFR_TUNE", p.tune);
    env_bool("OFR_UNSIGNED", p.unsigned_samples);
    return p;
}

static int run(int argc, char** argv) {
    if (argc >= 3 && std::string(argv[1]) == "--dump-ds") return dump_dualstream(argv[2]);
    // --float: encode a raw float32 PCM file (IEEE Float / "OFRX") instead of integer PCM.
    // --dualstream: encode a DualStream .ofs (and optional .ofc via OFR_CORRECTION).
    bool want_float = false, want_ds = false;
    std::vector<char*> pos;
    for (int i = 1; i < argc; i++) {
        if (std::string(argv[i]) == "--float") want_float = true;
        else if (std::string(argv[i]) == "--dualstream") want_ds = true;
        else pos.push_back(argv[i]);
    }
    if (pos.size() < 3) {
        fprintf(stderr, "usage: %s in.raw out.ofr samplerate [channels=1] [bps=16] [--float|--dualstream]\n", argv[0]);
        return 2;
    }
    int ch = (pos.size() >= 4) ? atoi(pos[3]) : 1;
    uint32_t rate = (uint32_t)atoi(pos[2]);
    int bps = want_float ? 32 : (pos.size() >= 5) ? atoi(pos[4]) : 16;
    OFR_EncodeParams params = params_from_env();

    std::vector<uint8_t> raw;
    if (!read_file(pos[0], raw)) { perror("in"); return 1; }

    std::vector<uint8_t> out, corr;
    std::vector<int32_t> recon;
    bool ok;
    if (want_float) {
        std::vector<float> s(raw.size() / 4);
        if (!s.empty()) memcpy(s.data(), raw.data(), s.size() * 4);
        ok = ofr_encode_float(s.data(), s.size() / (size_t)ch, ch, rate, params, out);
    } else if (want_ds) {
        int bytes = bps / 8;
        if (bytes < 1 || bytes > 4) { fprintf(stderr, "unsupported bit depth\n"); return 2; }
        OFR_DualStreamParams ds = ds_params_from_env();
        const uint32_t bias = ds.unsigned_samples ? (1u << (bps - 1)) : 0u;
        const int shleft = 32 - bps;
        std::vector<int32_t> s(raw.size() / (size_t)bytes);
        for (size_t i = 0; i < s.size(); i++) {
            uint32_t v = 0;
            for (int b = 0; b < bytes; b++) v |= (uint32_t)raw[i * (size_t)bytes + (size_t)b] << (8 * b);
            s[i] = (int32_t)((v - bias) << shleft) >> shleft;
        }
        const char* corr_path = getenv("OFR_CORRECTION");
        const char* recon_path = getenv("OFR_RECON_OUT");
        ok = ofr_encode_dualstream(s.data(), s.size() / (size_t)ch, ch, rate, bps, ds, out,
                                   corr_path ? &corr : nullptr, {}, {}, recon_path ? &recon : nullptr);
        if (ok && corr_path) {
            FILE* cf = fopen(corr_path, "wb");
            if (!cf) { perror("corr"); return 1; }
            fwrite(corr.data(), 1, corr.size(), cf);
            fclose(cf);
        }
        if (ok && recon_path) {
            FILE* rf = fopen(recon_path, "wb");
            if (!rf) { perror("recon"); return 1; }
            std::vector<uint8_t> rbuf(recon.size() * (size_t)bytes);
            for (size_t i = 0; i < recon.size(); i++) {
                uint32_t v = (uint32_t)recon[i] + bias;
                for (int b = 0; b < bytes; b++) rbuf[i * (size_t)bytes + (size_t)b] = (uint8_t)(v >> (8 * b));
            }
            if (!rbuf.empty()) fwrite(rbuf.data(), 1, rbuf.size(), rf);
            fclose(rf);
        }
    } else {
        int bytes = bps / 8;
        if (bytes < 1 || bytes > 4) { fprintf(stderr, "unsupported bit depth\n"); return 2; }
        std::vector<int32_t> s(raw.size() / (size_t)bytes);
        for (size_t i = 0; i < s.size(); i++) {
            uint32_t v = 0;
            for (int b = 0; b < bytes; b++) v |= (uint32_t)raw[i * (size_t)bytes + (size_t)b] << (8 * b);
            int shleft = 32 - bps;
            s[i] = (int32_t)(v << shleft) >> shleft;
        }
        ok = ofr_encode(s.data(), s.size() / (size_t)ch, ch, rate, bps, params, out);
    }
    if (!ok) { fprintf(stderr, "invalid encoder parameters\n"); return 1; }

    FILE* g = fopen(pos[1], "wb");
    if (!g) { perror("out"); return 1; }
    fwrite(out.data(), 1, out.size(), g);
    fclose(g);
    fprintf(stderr, "wrote %zu bytes (ch=%d bps=%d)\n", out.size(), ch, bps);
    return 0;
}

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& e) {
        fprintf(stderr, "Fatal error: %s\n", e.what());
        return 1;
    }
}
