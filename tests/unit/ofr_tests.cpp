// self-contained tests: everything here runs without the reference binaries.
#include "../../include/OptimFROG.h"
#include "../../include/md5.h"
#include "../../include/ofrdecomp.hpp"
#include "../../include/optimfrog_encoder.h"
#include <algorithm>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

static int failures = 0;
static int checks = 0;
#define CHECK(cond) do { checks++; if (!(cond)) { failures++; printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

namespace {

struct Rng {
    uint32_t s;
    explicit Rng(uint32_t seed) : s(seed) {}
    uint32_t next() { s = s * 1664525u + 1013904223u; return s >> 8; }
};

// music-like: a few partials and some noise, scaled to the bit depth
std::vector<int32_t> make_signal(uint64_t frames, int channels, int bps, uint32_t seed = 1) {
    std::vector<int32_t> s((size_t)(frames * (uint64_t)channels));
    Rng rng(seed);
    const double scale = std::ldexp(0.4, bps - 1);
    for (uint64_t i = 0; i < frames; i++) {
        for (int c = 0; c < channels; c++) {
            double t = (double)i;
            double v = 0.6 * std::sin(t * 0.031 + c) + 0.3 * std::sin(t * 0.0071) + 0.05 * std::sin(t * 0.33 + 2.0 * c);
            s[(size_t)i * (size_t)channels + (size_t)c] = (int32_t)(v * scale) + (int32_t)(rng.next() % 17) - 8;
        }
    }
    return s;
}

std::string temp_path(const char* name) {
    return (std::filesystem::temp_directory_path() / (std::string("ofrdecomp_test_") + name)).string();
}

void write_file(const std::string& path, const std::vector<uint8_t>& data) {
    FILE* f = fopen(path.c_str(), "wb");
    fwrite(data.data(), 1, data.size(), f);
    fclose(f);
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) return data;
    uint8_t buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) data.insert(data.end(), buf, buf + n);
    fclose(f);
    return data;
}

std::vector<int32_t> decode_all(const std::vector<uint8_t>& file) {
    ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
    return d.readAll();
}

std::vector<uint8_t> encode(const std::vector<int32_t>& s, int ch, int bps, const OFR_EncodeParams& p,
                            const std::vector<uint8_t>& head = {}, const std::vector<uint8_t>& tail = {}) {
    std::vector<uint8_t> file;
    bool ok = ofr_encode(s.data(), s.size() / (size_t)ch, ch, 44100, bps, p, file, head, tail);
    CHECK(ok);
    return file;
}

void test_range_coder_roundtrip() {
    enum Kind { UNIFORM, BITS, SPLIT, SYMBOL, GOLOMB };
    struct Op { Kind kind; uint32_t a, v; };
    const uint32_t NSYM = 37;
    Rng rng(1234);
    std::vector<Op> ops;
    for (int i = 0; i < 200000; i++) {
        switch (rng.next() % 5) {
        case 0: { uint32_t n = 2 + rng.next() % 60000; ops.push_back({UNIFORM, n, rng.next() % n}); break; }
        case 1: { uint32_t b = 1 + rng.next() % 20; ops.push_back({BITS, b, rng.next() & ((1u << b) - 1)}); break; }
        case 2: { uint32_t b = 1 + rng.next() % 24; ops.push_back({SPLIT, b, rng.next() & ((1u << b) - 1)}); break; }
        case 3: ops.push_back({SYMBOL, 0, rng.next() % NSYM}); break;
        default: ops.push_back({GOLOMB, 0, rng.next() % 2 ? 0 : 2 + rng.next() % 100000}); break;
        }
    }

    OFR_ModelContext enc_ctx, dec_ctx;
    enc_ctx.init(NSYM, 0x2000);
    dec_ctx.init(NSYM, 0x2000);
    OFR_RangeEncoder enc;
    for (const Op& op : ops) {
        switch (op.kind) {
        case UNIFORM: enc.encode_uniform(op.a, op.v); break;
        case BITS: enc.encode_bits(op.a, op.v); break;
        case SPLIT: enc.encode_split(op.a, op.v); break;
        case SYMBOL: enc.encode_symbol(enc_ctx, op.v); break;
        case GOLOMB: enc.encode_golomb(op.v); break;
        }
    }
    enc.flush();

    OFR_RangeCoder rc;
    rc.init(enc.out.data(), enc.out.size());
    int bad = 0;
    for (const Op& op : ops) {
        uint32_t v = 0;
        switch (op.kind) {
        case UNIFORM: v = rc.decode_uniform(op.a); break;
        case BITS: v = rc.read_uniform_bits(op.a); break;
        case SPLIT: v = rc.read_uniform_split(op.a); break;
        case SYMBOL: v = rc.decode_symbol(dec_ctx); break;
        case GOLOMB: v = rc.read_golomb(); break;
        }
        if (v != op.v) bad++;
    }
    CHECK(bad == 0);
}

// the vector tables have to give the same bytes as the reference's trees, also when a total is odd and
// overshoots the limit by one
void test_symbol_tables() {
    Rng rng(77);
    size_t odd = 0;
    for (uint32_t count : {2u, 4u, 8u, 16u, 24u, 32u, 40u, 112u, 176u, 240u}) {
        for (uint32_t favourite = 0; favourite < 12; favourite++) {
            std::vector<uint32_t> symbols(40000);
            for (uint32_t& v : symbols) v = (favourite && rng.next() % (3 * favourite)) ? (favourite * 7) % count : rng.next() % count;

            OFR_ModelContext tree;
            tree.init(count, 0x8000);
            OFR_SymbolTable table;
            table.init(count);
            OFR_RangeEncoder by_tree, by_table;
            for (uint32_t v : symbols) {
                odd += table.total == 0x7fff;
                by_tree.encode_symbol(tree, v);
                by_table.encode_symbol(table, v);
            }
            CHECK(tree.total_freq == table.total);
            by_tree.flush();
            by_table.flush();
            CHECK(by_tree.out == by_table.out);

            table.init(count);
            OFR_RangeCoder dec;
            dec.init(by_table.out.data(), by_table.out.size(), nullptr, OFR_RangeCoder::MAX_OVERRUN);
            bool same = true;
            for (uint32_t v : symbols) same = same && dec.decode_symbol(table) == v;
            CHECK(same);
        }
    }
    CHECK(odd > 0);

    // a broken range has to stop the encoder, not make it write forever
    OFR_RangeEncoder broken;
    broken.range = 0;
    bool threw = false;
    try { broken.renorm(); } catch (const std::logic_error&) { threw = true; }
    CHECK(threw && broken.out.empty());
}

void test_roundtrip_matrix() {
    for (int bps : {8, 16, 24, 32}) {
        for (int ch : {1, 2}) {
            std::vector<int32_t> s = make_signal(5000, ch, bps);
            for (int pred : {1, 2, 3}) {
                for (int ent : {1, 2, 3}) {
                    for (uint32_t block : {0u, 1500u}) {
                        OFR_EncodeParams p;
                        p.pred = pred;
                        p.ent = ent;
                        p.block_frames = block;
                        CHECK(decode_all(encode(s, ch, bps, p)) == s);
                    }
                }
            }
        }
    }
}

void test_cascades_and_presets() {
    for (int ch : {1, 2}) {
        std::vector<int32_t> s = make_signal(5000, ch, 16);
        for (int cascade = 0; cascade < OFR_CASCADE_COUNT; cascade++) {
            OFR_EncodeParams p;
            p.pred = 2;
            p.ent = 2;
            p.cascade = cascade;
            CHECK(decode_all(encode(s, ch, 16, p)) == s);
        }
        for (int level = 0; level <= OFR_PRESET_MAX; level++) CHECK(decode_all(encode(s, ch, 16, ofr_preset_params(level))) == s);
    }
}

// samples that are all multiples of a step, plus an offset, cost as much as the undivided ones
void test_common_step() {
    struct Case { int bps; int64_t step, offset; };
    for (int ch : {1, 2}) {
        const std::vector<int32_t> s = make_signal(6000, ch, 12);
        const size_t plain = encode(s, ch, 16, OFR_EncodeParams()).size();
        for (const Case& c : {Case{16, 7, 3}, Case{24, 256, 0}, Case{24, 1000, -499}, Case{32, 65536, 0}, Case{32, 500001, 250000}}) {
            std::vector<int32_t> spaced(s.size());
            for (size_t i = 0; i < s.size(); i++) spaced[i] = (int32_t)(s[i] * c.step + c.offset);
            const std::vector<uint8_t> file = encode(spaced, ch, c.bps, OFR_EncodeParams());
            CHECK(decode_all(file) == spaced);
            CHECK(file.size() <= plain + 40);
        }
    }
    std::vector<int32_t> extremes;
    Rng rng(5);
    for (int i = 0; i < 2000; i++) extremes.push_back(rng.next() % 3 ? INT32_MIN : INT32_MAX);
    const std::vector<uint8_t> file = encode(extremes, 1, 32, OFR_EncodeParams());
    CHECK(decode_all(file) == extremes);
    CHECK(file.size() < 1000);
}

void test_edge_lengths() {
    for (uint64_t frames : {0ull, 1ull, 2ull, 3ull, 31ull, 33ull, 1024ull}) {
        for (int ch : {1, 2}) {
            std::vector<int32_t> s = make_signal(frames, ch, 16);
            for (int pred : {1, 2, 3}) {
                OFR_EncodeParams p;
                p.pred = pred;
                CHECK(decode_all(encode(s, ch, 16, p)) == s);
            }
            CHECK(decode_all(encode(s, ch, 16, ofr_preset_params(OFR_PRESET_MAX))) == s);
        }
    }
    // full scale, including the most negative value
    std::vector<int32_t> s = {INT32_MIN, INT32_MAX, 0, -1, 1, INT32_MIN, INT32_MAX, INT32_MIN};
    OFR_EncodeParams p;
    CHECK(decode_all(encode(s, 2, 32, p)) == s);
}

void test_invalid_params() {
    std::vector<int32_t> s = make_signal(100, 2, 16);
    std::vector<uint8_t> file;
    OFR_EncodeParams p;
    CHECK(!ofr_encode(s.data(), 100, 3, 44100, 16, p, file));
    CHECK(!ofr_encode(s.data(), 100, 2, 44100, 12, p, file));
    p.pred = 4;
    CHECK(!ofr_encode(s.data(), 100, 2, 44100, 16, p, file));
    p = OFR_EncodeParams();
    p.stereo_order_idx = 8;   // order 256: past what the format's predictor can hold
    CHECK(!ofr_encode(s.data(), 100, 2, 44100, 16, p, file));
    p = OFR_EncodeParams();
    p.cascade = OFR_CASCADE_COUNT;
    CHECK(!ofr_encode(s.data(), 100, 2, 44100, 16, p, file));
    p = OFR_EncodeParams();
    p.mono_order = 129;
    CHECK(!ofr_encode(s.data(), 100, 1, 44100, 16, p, file));
    p.mono_order = 128;
    CHECK(ofr_encode(s.data(), 100, 1, 44100, 16, p, file));
}

void test_blocks_may_switch_type() {
    const int ch = 2;
    std::vector<int32_t> s = make_signal(4000, ch, 16);
    const int types[][2] = {{1, 1}, {3, 3}, {2, 2}, {1, 3}, {3, 1}, {2, 3}, {1, 2}, {3, 2}};
    const uint32_t per_block = 500;

    std::vector<OFR_EncodedBlock> blocks;
    for (size_t b = 0; b < 8; b++) {
        OFR_EncodeParams p;
        p.pred = types[b][0];
        p.ent = types[b][1];
        blocks.push_back(ofr_encode_comp_block(s.data() + b * per_block * ch, per_block, ch, 16, 3, p));
    }
    std::vector<uint8_t> file;
    ofr_assemble_file(false, s.size(), 3, ch, 44100, blocks, file, {}, {});
    CHECK(decode_all(file) == s);
}

void test_search_and_threads() {
    std::vector<int32_t> s = make_signal(6000, 2, 16);
    OFR_EncodeParams plain;
    plain.block_frames = 1500;

    OFR_EncodeParams search = plain;
    search.search = true;
    std::vector<uint8_t> best = encode(s, 2, 16, search);
    CHECK(decode_all(best) == s);
    CHECK(best.size() <= encode(s, 2, 16, plain).size());

    search.threads = 4;
    CHECK(encode(s, 2, 16, search) == best);
}

void test_unsigned_samples() {
    std::vector<int32_t> s = make_signal(1000, 1, 8);
    OFR_EncodeParams p;
    p.unsigned_samples = true;
    std::vector<uint8_t> file = encode(s, 1, 8, p);
    std::string path = temp_path("unsigned.ofr");
    write_file(path, file);

    void* d = OptimFROG_createInstance();
    CHECK(OptimFROG_open(d, path.c_str()) == C_TRUE);
    OptimFROG_Info info{};
    OptimFROG_getInfo(d, &info);
    CHECK(strcmp(info.sampleType, "UINT8") == 0);
    std::vector<uint8_t> bytes(1000);
    CHECK(OptimFROG_read(d, bytes.data(), 1000) == 1000);
    bool same = true;
    for (size_t i = 0; i < bytes.size(); i++) same = same && bytes[i] == (uint8_t)(s[i] + 128);
    CHECK(same);
    OptimFROG_destroyInstance(d);
    remove(path.c_str());
}

void test_float() {
    const uint32_t specials[] = {0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00001, 0x00000001, 0x80000001,
                                 0x007fffff, 0x3f800000, 0xbf800000, 0x7f7fffff, 0x00800000};
    for (int ch : {1, 2}) {
        for (uint32_t block : {0u, 700u}) {
            std::vector<float> s(4000);
            Rng rng(3);
            for (size_t i = 0; i < s.size(); i++) {
                uint32_t bits;
                float f = 0.5f * std::sin((float)i * 0.02f) + (float)(rng.next() % 1000) * 1e-6f;
                memcpy(&bits, &f, 4);
                if (i % 97 == 0) bits = specials[(i / 97) % 12];
                memcpy(&s[i], &bits, 4);
            }
            OFR_EncodeParams p;
            p.block_frames = block;
            std::vector<uint8_t> file;
            CHECK(ofr_encode_float(s.data(), s.size() / (size_t)ch, ch, 44100, p, file));

            ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
            CHECK(d.info().isFloat);
            std::vector<int32_t> out = d.readAll();
            CHECK(out.size() == s.size() && memcmp(out.data(), s.data(), s.size() * 4) == 0);
            CHECK(!d.hadRecoverableErrors());
        }
    }
}

// every subnormal magnitude class, alone in a block and next to ordinary samples
void test_subnormals() {
    for (int mix = 0; mix < 2; mix++) {
        std::vector<uint32_t> bits;
        for (int shift = 0; shift < 23; shift++) {
            for (uint32_t low : {0u, 1u, 0x155555u}) {
                uint32_t mant = (1u << shift) | (low & ((1u << shift) - 1));
                bits.push_back(mant);
                bits.push_back(0x80000000u | mant);
                if (mix) bits.push_back(0x3f123456u);
            }
        }
        bits.push_back(0x007fffff);
        std::vector<uint8_t> file;
        CHECK(ofr_encode_float((const float*)bits.data(), bits.size(), 1, 44100, OFR_EncodeParams(), file));
        std::vector<int32_t> out = decode_all(file);
        CHECK(out.size() == bits.size() && memcmp(out.data(), bits.data(), bits.size() * 4) == 0);
    }
}

// a single float block larger than what the decoder used to buffer
void test_large_float_block() {
    std::vector<float> s(1200000);
    for (size_t i = 0; i < s.size(); i++) s[i] = 0.25f * std::sin((float)i * 0.01f);
    std::vector<uint8_t> file;
    CHECK(ofr_encode_float(s.data(), s.size() / 2, 2, 44100, OFR_EncodeParams(), file));
    std::vector<int32_t> out = decode_all(file);
    CHECK(out.size() == s.size() && memcmp(out.data(), s.data(), s.size() * 4) == 0);
}

// a read request larger than what the decoder used to buffer
void test_large_read_request() {
    std::vector<int32_t> s = make_signal(600000, 2, 16);
    OFR_EncodeParams p;
    p.mono_order = 12;
    p.stereo_order_idx = 0;
    std::string path = temp_path("large.ofr");
    write_file(path, encode(s, 2, 16, p));

    void* d = OptimFROG_createInstance();
    CHECK(OptimFROG_open(d, path.c_str()) == C_TRUE);
    std::vector<int16_t> pcm(s.size());
    CHECK(OptimFROG_read(d, pcm.data(), 600000) == 600000);
    bool same = true;
    for (size_t i = 0; i < s.size(); i++) same = same && pcm[i] == s[i];
    CHECK(same);
    OptimFROG_destroyInstance(d);
    remove(path.c_str());
}

void append_id3v1(std::vector<uint8_t>& f) {
    uint8_t t[128] = {0};
    memcpy(t, "TAG", 3);
    memcpy(t + 3, "  Title in ID3  ", 16);
    memcpy(t + 33, "Artist", 6);
    memcpy(t + 93, "1999", 4);
    memcpy(t + 97, "comment", 7);
    t[126] = 7;     // track
    t[127] = 17;    // Rock
    f.insert(f.end(), t, t + 128);
}

void append_ape(std::vector<uint8_t>& f) {
    std::vector<uint8_t> items;
    auto item = [&items](const char* key, const char* value, uint32_t flags) {
        ofr_put32(items, (uint32_t)strlen(value));
        ofr_put32(items, flags);
        items.insert(items.end(), key, key + strlen(key) + 1);
        items.insert(items.end(), value, value + strlen(value));
    };
    item("title", "Title in APE", 0);
    item("Album", "An album", 0);
    item("Cover", "binary", 2);

    f.insert(f.end(), items.begin(), items.end());
    const char* id = "APETAGEX";
    f.insert(f.end(), id, id + 8);
    ofr_put32(f, 2000);
    ofr_put32(f, (uint32_t)items.size() + 32);
    ofr_put32(f, 3);
    ofr_put32(f, 0);
    f.insert(f.end(), 8, 0);
}

void test_c_api() {
    std::vector<int32_t> s = make_signal(20000, 2, 16);
    std::vector<uint8_t> head = {'h', 'e', 'a', 'd'}, tail = {'t', 'a', 'i', 'l', '!'};
    OFR_EncodeParams p;
    p.block_frames = 3000;
    std::vector<uint8_t> file = encode(s, 2, 16, p, head, tail);
    std::string path = temp_path("capi.ofr"), out = temp_path("capi.raw");
    write_file(path, file);

    CHECK(OptimFROG_getVersion() == 5100);

    void* d = OptimFROG_createInstance();
    CHECK(d != nullptr);
    CHECK(OptimFROG_close(d) == C_FALSE);
    CHECK(OptimFROG_open(d, "/nonexistent/file.ofr") == C_FALSE);
    CHECK(OptimFROG_open(d, path.c_str()) == C_TRUE);
    CHECK(OptimFROG_seekable(d) == C_TRUE);

    OptimFROG_Info info{};
    CHECK(OptimFROG_getInfo(d, &info) == C_TRUE);
    CHECK(info.channels == 2 && info.samplerate == 44100 && info.bitspersample == 16 && info.noPoints == 20000);
    CHECK(strcmp(info.sampleType, "SINT16") == 0 && strcmp(info.channelConfig, "STEREO_LR") == 0);
    CHECK(info.version == 5100 && info.length_ms == 453);
    CHECK(info.originalSize == 80000 + 4 && info.compressedSize == (sInt64_t)file.size());

    // both sizes can be queried: too small a buffer copies nothing and reports the size
    char small[8] = {0};
    CHECK(OptimFROG_readHead(d, small, 2) == 4 && small[0] == 0);
    CHECK(OptimFROG_readHead(d, small, sizeof(small)) == 4 && memcmp(small, "head", 4) == 0);
    CHECK(OptimFROG_readTail(d, small, sizeof(small)) == -1);

    std::vector<int16_t> pcm(s.size());
    CHECK(OptimFROG_read(d, pcm.data(), 20000) == 20000);
    CHECK(OptimFROG_getPos(d) == 20000);
    CHECK(OptimFROG_read(d, pcm.data(), 10) == 0);
    CHECK(OptimFROG_readTail(d, nullptr, 0) == 5);
    CHECK(OptimFROG_readTail(d, small, sizeof(small)) == 5 && memcmp(small, "tail!", 5) == 0);
    CHECK(OptimFROG_recoverableErrors(d) == C_FALSE);
    CHECK(OptimFROG_close(d) == C_TRUE);
    CHECK(OptimFROG_close(d) == C_FALSE);
    OptimFROG_destroyInstance(d);

    // max16bit keeps the top 16 bits of wider samples
    std::vector<int32_t> s24 = make_signal(100, 1, 24);
    std::string path24 = temp_path("capi24.ofr");
    write_file(path24, encode(s24, 1, 24, OFR_EncodeParams()));
    d = OptimFROG_createInstance();
    CHECK(OptimFROG_open(d, path24.c_str(), C_FALSE) == C_TRUE);
    std::vector<int16_t> pcm16(100);
    CHECK(OptimFROG_read(d, pcm16.data(), 100, C_TRUE) == 100);
    CHECK(pcm16[50] == (int16_t)(s24[50] >> 8));
    OptimFROG_destroyInstance(d);
    remove(path24.c_str());

    // decodeFile puts head, audio and tail back together
    int calls = 0;
    auto progress = [](void* param, Float64_t) { ++*(int*)param; };
    CHECK(OptimFROG_decodeFile(path.c_str(), out.c_str(), progress, &calls) == OptimFROG_NoError);
    CHECK(calls > 0);
    std::vector<uint8_t> decoded = read_file(out);
    CHECK(decoded.size() == head.size() + s.size() * 2 + tail.size());
    bool same = memcmp(decoded.data(), head.data(), head.size()) == 0;
    for (size_t i = 0; i < s.size(); i++) {
        int16_t v;
        memcpy(&v, &decoded[head.size() + i * 2], 2);
        same = same && v == s[i];
    }
    CHECK(same && memcmp(&decoded[decoded.size() - tail.size()], tail.data(), tail.size()) == 0);
    CHECK(OptimFROG_decodeFile("/nonexistent/file.ofr", out.c_str()) == OptimFROG_OpenError);
    CHECK(OptimFROG_decodeFile(path.c_str(), "/nonexistent/dir/out.raw") == OptimFROG_WriteError);

    OptimFROG_Info info2{};
    CHECK(OptimFROG_infoFile(path.c_str(), &info2) == OptimFROG_NoError);
    CHECK(info2.noPoints == 20000);
    CHECK(OptimFROG_infoFile("/nonexistent/file.ofr", &info2) == OptimFROG_OpenError);

    remove(path.c_str());
    remove(out.c_str());
}

void test_tags() {
    std::vector<uint8_t> file = encode(make_signal(100, 1, 16), 1, 16, OFR_EncodeParams());
    append_ape(file);
    append_id3v1(file);
    std::string path = temp_path("tags.ofr");
    write_file(path, file);

    OptimFROG_Info info{};
    OptimFROG_Tags tags{};
    CHECK(OptimFROG_infoFile(path.c_str(), &info, &tags) == OptimFROG_NoError);
    auto value = [&tags](const char* key) -> std::string {
        for (uInt32_t i = 0; i < tags.keyCount; i++) if (strcmp(tags.keys[i], key) == 0) return tags.values[i];
        return {};
    };
    CHECK(value("Title") == "Title in APE");   // the APE tag wins, under the first spelling of the key
    CHECK(value("Artist") == "Artist");
    CHECK(value("Album") == "An album");
    CHECK(value("Year") == "1999");
    CHECK(value("Comment") == "comment");
    CHECK(value("Track") == "7");
    CHECK(value("Genre") == "Rock");
    CHECK(value("Cover").empty());
    OptimFROG_freeTags(&tags);
    CHECK(tags.keyCount == 0);

    void* d = OptimFROG_createInstance();
    CHECK(OptimFROG_open(d, path.c_str(), C_FALSE) == C_TRUE);
    CHECK(OptimFROG_getTags(d, &tags) == C_FALSE && tags.keyCount == 0);
    OptimFROG_destroyInstance(d);

    ofrdecomp::Decoder decoder(path);
    CHECK(decoder.tags().size() == 7);
    remove(path.c_str());
}

// the reader must be released: batch use runs out of file descriptors otherwise
void test_no_descriptor_leak() {
    std::string path = temp_path("fd.ofr");
    write_file(path, encode(make_signal(50, 1, 16), 1, 16, OFR_EncodeParams()));
    bool ok = true;
    for (int i = 0; i < 20000 && ok; i++) {
        void* d = OptimFROG_createInstance();
        ok = OptimFROG_open(d, path.c_str()) == C_TRUE;
        OptimFROG_destroyInstance(d);
    }
    CHECK(ok);
    remove(path.c_str());
}

struct CountingReader {
    const std::vector<uint8_t>* data;
    size_t pos = 0;
    int closes = 0;
};

void test_reader_is_closed_once() {
    static ReadInterface ri = {
        [](void* i) -> condition_t { ((CountingReader*)i)->closes++; return C_TRUE; },
        [](void* i, void* dest, uInt32_t n) -> sInt32_t {
            auto* r = (CountingReader*)i;
            size_t got = std::min<size_t>(n, r->data->size() - r->pos);
            if (got) memcpy(dest, r->data->data() + r->pos, got);
            r->pos += got;
            return (sInt32_t)got;
        },
        [](void*) -> condition_t { return C_FALSE; },
        [](void*) -> condition_t { return C_FALSE; },
        [](void*) -> sInt64_t { return 0; },
        [](void*) -> sInt64_t { return 0; },
        [](void*, sInt64_t) -> condition_t { return C_FALSE; },
    };

    std::vector<uint8_t> file = encode(make_signal(500, 2, 16), 2, 16, OFR_EncodeParams());
    CountingReader good{&file};
    void* d = OptimFROG_createInstance();
    CHECK(OptimFROG_openExt(d, &ri, &good) == C_TRUE);
    CHECK(OptimFROG_seekable(d) == C_FALSE);
    CHECK(OptimFROG_seekPoint(d, 10) == C_FALSE);
    CHECK(OptimFROG_close(d) == C_TRUE);
    CHECK(good.closes == 1);
    OptimFROG_destroyInstance(d);
    CHECK(good.closes == 1);

    std::vector<uint8_t> junk(100, 0x55);
    CountingReader bad{&junk};
    d = OptimFROG_createInstance();
    CHECK(OptimFROG_openExt(d, &ri, &bad) == C_FALSE);
    OptimFROG_destroyInstance(d);
    CHECK(bad.closes == 1);
}

void test_seek() {
    for (int ch : {1, 2}) {
        std::vector<int32_t> s = make_signal(30000, ch, 16);
        OFR_EncodeParams p;
        p.block_frames = 2500;
        std::vector<uint8_t> file = encode(s, ch, 16, p);

        ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
        CHECK(d.seekable());
        Rng rng(11);
        std::vector<int32_t> got(200 * (size_t)ch);
        for (int i = 0; i < 60; i++) {
            int64_t frame = rng.next() % 29000;
            CHECK(d.seek(frame));
            CHECK(d.pos() == frame);
            CHECK(d.read(got, 200) == 200);
            CHECK(memcmp(got.data(), &s[(size_t)frame * (size_t)ch], got.size() * 4) == 0);
        }
        CHECK(!d.seek(30000));
        CHECK(!d.seek(-1));
        CHECK(d.seekTime(100));
        CHECK(d.pos() == 4410);
        CHECK(!d.hadRecoverableErrors());
    }

    // float blocks are followed by their DETA sub-block
    std::vector<float> f(20000);
    for (size_t i = 0; i < f.size(); i++) f[i] = std::sin((float)i * 0.05f);
    OFR_EncodeParams p;
    p.block_frames = 3000;
    std::vector<uint8_t> file;
    CHECK(ofr_encode_float(f.data(), f.size(), 1, 44100, p, file));
    ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
    std::vector<int32_t> got(100);
    for (int64_t frame : {15000, 200, 19000, 3100}) {
        CHECK(d.seek(frame));
        CHECK(d.read(got, 100) == 100);
        CHECK(memcmp(got.data(), &f[(size_t)frame], 400) == 0);
    }
}

void test_modern_api() {
    std::vector<int32_t> s = make_signal(3000, 2, 24);
    std::vector<uint8_t> head = {1, 2, 3}, tail = {4, 5};
    ofrdecomp::EncodeOptions options;
    options.predictor = 3;
    options.entropy = 2;
    options.blockFrames = 1000;
    std::vector<uint8_t> file = ofrdecomp::Encoder::encode(s, 2, 48000, 24, options, head, tail);

    ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
    ofrdecomp::Info info = d.info();
    CHECK(info.channels == 2 && info.samplerate == 48000 && info.bitspersample == 24 && info.noPoints == 3000);
    CHECK(info.sampleType == "SINT24" && info.channelConfig == "STEREO_LR" && !info.isFloat);
    CHECK(std::vector<uint8_t>(d.head().begin(), d.head().end()) == head);
    bool threw = false;
    try { d.tail(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
    CHECK(threw);
    CHECK(d.readAll() == s);
    CHECK(std::vector<uint8_t>(d.tail().begin(), d.tail().end()) == tail);

    file = ofrdecomp::Encoder::encode(s, 2, 48000, 24, ofrdecomp::EncodeOptions::preset(ofrdecomp::EncodeOptions::maxPreset));
    CHECK(ofrdecomp::Decoder(std::span<const uint8_t>(file)).readAll() == s);

    ofrdecomp::Decoder moved = std::move(d);
    CHECK(moved.pos() == 3000);

    threw = false;
    std::vector<int32_t> small(10);
    try { moved.read(small, 100); } catch (const ofrdecomp::DecodeError&) { threw = true; }
    CHECK(threw);

    threw = false;
    try { ofrdecomp::Decoder missing(std::string("/nonexistent/file.ofr")); } catch (const ofrdecomp::DecodeError& e) { threw = e.code() == OptimFROG_OpenError; }
    CHECK(threw);

    threw = false;
    try { ofrdecomp::Encoder::encode(s, 3, 44100, 16); } catch (const ofrdecomp::EncodeError&) { threw = true; }
    CHECK(threw);

    struct Sequential : ofrdecomp::Stream {
        const std::vector<uint8_t>& data;
        size_t pos = 0;
        explicit Sequential(const std::vector<uint8_t>& d) : data(d) {}
        size_t read(void* dest, size_t count) override {
            size_t n = std::min(count, data.size() - pos);
            memcpy(dest, data.data() + pos, n);
            pos += n;
            return n;
        }
    };
    ofrdecomp::Decoder streaming(std::make_unique<Sequential>(file));
    CHECK(!streaming.seekable());
    CHECK(!streaming.seek(10));
    CHECK(streaming.tags().empty());
    CHECK(streaming.readAll() == s);
}

// damage must never crash, hang or read out of bounds, and has to show up in the flag
void test_corruption() {
    Rng rng(99);
    const int types[][2] = {{1, 1}, {1, 2}, {1, 3}, {2, 1}, {3, 2}, {3, 3}};
    for (int ch : {1, 2}) {
        std::vector<int32_t> s = make_signal(3000, ch, 16);
        for (const auto& t : types) {
            OFR_EncodeParams p;
            p.pred = t[0];
            p.ent = t[1];
            p.block_frames = 1000;
            std::vector<uint8_t> file = encode(s, ch, 16, p);

            for (int round = 0; round < 60; round++) {
                std::vector<uint8_t> bad = file;
                size_t pos = 40 + rng.next() % (bad.size() - 40);
                bad[pos] ^= (uint8_t)(1u << (rng.next() % 8));
                ofrdecomp::Decoder d{std::span<const uint8_t>(bad)};
                std::vector<int32_t> out(s.size());
                size_t got = 0;
                try { got = d.read(out, s.size() / (size_t)ch); } catch (const ofrdecomp::DecodeError&) {}
                bool clean = got * (size_t)ch == s.size() && out == s;
                CHECK(clean || d.hadRecoverableErrors() || got * (size_t)ch < s.size());
            }

            for (size_t cut : {file.size() - 1, file.size() - 40, file.size() / 2, (size_t)60}) {
                std::vector<uint8_t> bad(file.begin(), file.begin() + (long)cut);
                try {
                    ofrdecomp::Decoder d{std::span<const uint8_t>(bad)};
                    std::vector<int32_t> out = d.readAll();
                    CHECK(out.size() < s.size() || d.hadRecoverableErrors() || cut == file.size() - 1);
                } catch (const ofrdecomp::DecodeError&) {}
            }
        }
    }

    // a damaged block doesn't take the following ones with it
    std::vector<int32_t> s = make_signal(4000, 2, 16);
    OFR_EncodeParams p;
    p.block_frames = 1000;
    std::vector<uint8_t> file = encode(s, 2, 16, p);
    size_t comp = 0;
    int seen = 0;
    for (size_t i = 0; i + 4 < file.size() && seen < 2; i++) {
        if (memcmp(&file[i], "COMP", 4) == 0) { comp = i; seen++; }
    }
    file[comp + 18] = 0x3f;   // the second block's type word: post type 63
    ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
    std::vector<int32_t> out = d.readAll();
    CHECK(d.hadRecoverableErrors());
    CHECK(out.size() == s.size());
    CHECK(memcmp(out.data(), s.data(), 2000 * 4) == 0);
    bool silent = true;
    for (size_t i = 2000; i < 4000; i++) silent = silent && out[i] == 0;
    CHECK(silent);
    CHECK(memcmp(out.data() + 4000, s.data() + 4000, (s.size() - 4000) * 4) == 0);
}

// losing the block structure ends the stream for good, however many reads follow
void test_read_after_fatal_error() {
    std::vector<int32_t> s = make_signal(2000, 1, 16);
    OFR_EncodeParams p;
    p.block_frames = 1000;
    std::vector<uint8_t> file = encode(s, 1, 16, p);
    size_t first = 0, second = 0;
    for (size_t i = 0; i + 4 < file.size(); i++) {
        if (memcmp(&file[i], "COMP", 4) == 0) {
            if (first == 0) first = i;
            else { second = i; break; }
        }
    }
    file[first + 18] = 0x3f;      // first block unusable...
    file.resize(second + 2);      // ...and the next one cut inside its magic

    ofrdecomp::Decoder d{std::span<const uint8_t>(file)};
    std::vector<int32_t> out(2000);
    CHECK(d.read(out, 1500) == 1000);
    bool threw = false;
    for (int i = 0; i < 3; i++) {
        try { d.read(out, 1000); } catch (const ofrdecomp::DecodeError&) { threw = true; }
    }
    CHECK(threw);
    CHECK(d.hadRecoverableErrors());
}

void test_rejected_headers() {
    auto rejected = [](std::vector<uint8_t> data) {
        try {
            ofrdecomp::Decoder d{std::span<const uint8_t>(data)};
        } catch (const ofrdecomp::DecodeError&) {
            return true;
        }
        return false;
    };
    std::vector<uint8_t> file = encode(make_signal(100, 1, 16), 1, 16, OFR_EncodeParams());
    CHECK(!rejected(file));
    CHECK(rejected({}));
    CHECK(rejected({'*', 'R', 'I', 'F', 'F', 0, 0, 0}));
    std::vector<uint8_t> bad = file;
    bad[14] = 11;                 // sample type
    CHECK(rejected(bad));
    bad = file;
    bad[15] = 2;                  // channel configuration
    CHECK(rejected(bad));
    bad = file;
    bad[4] = 12;                  // 4.5 alpha main block
    CHECK(rejected(bad));
    bad = file;
    bad[23] = 0xff; bad[24] = 0xff;   // needs a newer decoder
    CHECK(rejected(bad));

    // a self-extracting stub in front of the stream is fine
    std::vector<uint8_t> sfx(5000, 0x90);
    sfx.insert(sfx.end(), file.begin(), file.end());
    CHECK(!rejected(sfx));
}

void test_post_processor() {
    // DualStream: identity blocks clamp to the full sample range, not to the stored min/max
    OFR_PostProcessor pp;
    pp.m_channels = 1;
    pp.full_range_clamp = true;
    pp.min_val_L = -32768;
    pp.max_val_L = 32767;
    int32_t v[] = {40000, -40000, 123};
    pp.decode(v, 3);
    CHECK(v[0] == 32767 && v[1] == -32768 && v[2] == 123);

    // lossless identity blocks are left alone
    pp.full_range_clamp = false;
    pp.min_val_L = -10;
    pp.max_val_L = 10;
    int32_t w[] = {40000};
    pp.decode(w, 1);
    CHECK(w[0] == 40000);

    // and scaled ones are reconstructed
    pp.mult_L = 4;
    pp.offset_L = 2;
    pp.min_val_L = -100;
    pp.max_val_L = 100;
    int32_t x[] = {3, 1000, -1000};
    pp.decode(x, 3);
    CHECK(x[0] == 14 && x[1] == 100 && x[2] == -100);
}

static bool has_post2_block(const std::vector<uint8_t>& file) {
    for (size_t i = 0; i + 20 <= file.size(); i++) {
        if (memcmp(&file[i], "COMP", 4) == 0) {
            uint16_t reserved = (uint16_t)file[i + 18] | ((uint16_t)file[i + 19] << 8);
            if ((reserved & 0x3fu) == 2u) return true;
        }
    }
    return false;
}

void test_post2_remap() {
    // presets: off for preset 0, on for presets 1..max (both internal params and C++ API)
    CHECK(!ofr_preset_params(0).remap);
    CHECK(!ofrdecomp::EncodeOptions::preset(0).remap);
    for (int lvl = 1; lvl <= OFR_PRESET_MAX; lvl++) {
        CHECK(ofr_preset_params(lvl).remap);
        CHECK(ofrdecomp::EncodeOptions::preset(lvl).remap);
    }

    auto clamp_bits = [](int64_t v, int bps) -> int32_t {
        const int64_t lo = -((int64_t)1 << (bps - 1));
        const int64_t hi = ((int64_t)1 << (bps - 1)) - 1;
        return (int32_t)std::clamp(v, lo, hi);
    };

    Rng rng(2026);
    auto rand_gauss = [&]() -> double {
        double s = 0.0;
        for (int k = 0; k < 6; k++) s += ((double)(rng.next() & 0xffffu) / 32767.5) - 1.0;
        return s / 6.0;
    };

    auto make_gap = [&](bool tone, int ch, int bps, double gain, size_t n) {
        const int64_t amp = ((int64_t)1 << (bps - 1)) - 1;
        const int64_t max_in = std::max<int64_t>(1, (int64_t)((double)amp / gain) - 2);
        const double sc = (bps == 16) ? 0.2 : 0.7;
        const int dith = (bps == 8) ? 1 : (bps == 16 ? 6 : 64);
        std::vector<int32_t> s(n * (size_t)ch);
        for (size_t i = 0; i < n; i++) {
            for (int c = 0; c < ch; c++) {
                int64_t base;
                if (!tone) {
                    base = (int64_t)(rand_gauss() * (double)max_in * sc);
                } else {
                    const double w = 0.55 * std::sin((double)i * 0.05 + (double)c * 0.7)
                                   + 0.30 * std::sin((double)i * 0.131 + (double)c * 1.1)
                                   + 0.15 * std::sin((double)i * 0.011);
                    const int d = (int)(rng.next() % (uint32_t)(2 * dith + 1)) - dith;
                    base = (int64_t)((double)max_in * sc * w) + d;
                }
                s[i * (size_t)ch + (size_t)c] = clamp_bits((int64_t)std::llround((double)base * gain), bps);
            }
        }
        return s;
    };

    // noise and tones with gains 1.1, 1.5, 2.3, 3.7 at 8, 16, 24 bits, mono and stereo
    const double gains[] = {1.1, 1.5, 2.3, 3.7};
    for (int bps : {8, 16, 24}) {
        for (int ch : {1, 2}) {
            for (bool tone : {false, true}) {
                for (double g : gains) {
                    const std::vector<int32_t> s = make_gap(tone, ch, bps, g, 4000);
                    OFR_EncodeParams off = ofr_preset_params(2);
                    off.remap = false;
                    OFR_EncodeParams on = off;
                    on.remap = true;
                    const std::vector<uint8_t> f_off = encode(s, ch, bps, off);
                    const std::vector<uint8_t> f_on = encode(s, ch, bps, on);
                    CHECK(f_on.size() <= f_off.size());
                    if (g >= 1.5) CHECK(has_post2_block(f_on) && f_on.size() < f_off.size());
                    CHECK(decode_all(f_on) == s);
                }
            }
        }
    }

    // stereo where only one channel has gaps
    {
        std::vector<int32_t> s(8000);
        const int max_in = (int)(32767.0 / 2.3) - 2;
        for (size_t i = 0; i < 4000; i++) {
            s[2 * i] = clamp_bits((int64_t)std::llround((double)(int)(rand_gauss() * max_in * 0.2) * 2.3), 16);
            s[2 * i + 1] = clamp_bits((int64_t)(rand_gauss() * 32767.0 * 0.2), 16);
        }
        OFR_EncodeParams off = ofr_preset_params(2);
        off.remap = false;
        OFR_EncodeParams on = off;
        on.remap = true;
        const std::vector<uint8_t> f_off = encode(s, 2, 16, off);
        const std::vector<uint8_t> f_on = encode(s, 2, 16, on);
        CHECK(has_post2_block(f_on));
        CHECK(f_on.size() < f_off.size());
        CHECK(decode_all(f_on) == s);
    }

    // isolated missing values (both dense with a few holes, and gained with a few holes)
    {
        std::vector<int32_t> dense(4000);
        for (size_t i = 0; i < dense.size(); i++) {
            int32_t v = (int32_t)(rand_gauss() * 800.0);
            if (v == -100 || v == -17 || v == 12 || v == 55 || v == 140) v++;
            dense[i] = v;
        }
        OFR_EncodeParams off = ofr_preset_params(2);
        off.remap = false;
        OFR_EncodeParams on = off;
        on.remap = true;
        const std::vector<uint8_t> f_off = encode(dense, 1, 16, off);
        const std::vector<uint8_t> f_on = encode(dense, 1, 16, on);
        CHECK(f_on.size() <= f_off.size());
        CHECK(decode_all(f_on) == dense);

        std::vector<int32_t> gained = make_gap(false, 1, 16, 1.5, 4000);
        for (int32_t& v : gained) if (v == -15 || v == 9 || v == 24 || v == 60) v += 3;
        const std::vector<uint8_t> g_off = encode(gained, 1, 16, off);
        const std::vector<uint8_t> g_on = encode(gained, 1, 16, on);
        CHECK(has_post2_block(g_on));
        CHECK(g_on.size() < g_off.size());
        CHECK(decode_all(g_on) == gained);
    }

    // isolated extra values on top of a gained signal (exercises c0=1 and c1/c2/c3)
    {
        std::vector<int32_t> s = make_gap(false, 1, 16, 2.3, 4000);
        for (size_t j = 0; j < 25; j++) {
            size_t idx = (j * 137 + 11) % s.size();
            s[idx] = clamp_bits((int64_t)s[idx] + 1, 16);
        }
        OFR_EncodeParams off = ofr_preset_params(2);
        off.remap = false;
        OFR_EncodeParams on = off;
        on.remap = true;
        const std::vector<uint8_t> f_off = encode(s, 1, 16, off);
        const std::vector<uint8_t> f_on = encode(s, 1, 16, on);
        CHECK(has_post2_block(f_on));
        CHECK(f_on.size() < f_off.size());
        CHECK(decode_all(f_on) == s);
    }

    // quiet 16-bit audio inside a 24-bit file: the search must find the whole step, not a submultiple
    for (double g : {0.5012, 0.7, 0.8913, 0.9441}) {
        for (int peak : {4000, 25000}) {
            std::vector<int32_t> src(40000), s(src.size());
            for (size_t i = 0; i < src.size(); i++) {
                const double w = 0.6 * std::sin((double)i * 0.013) + 0.4 * std::sin((double)i * 0.0471);
                src[i] = (int32_t)std::llround((w * 0.8 + rand_gauss() * 0.2) * peak);
                s[i] = (int32_t)std::llround((double)src[i] * 256.0 * g);
            }
            const std::vector<uint8_t> f_src = encode(src, 1, 16, ofr_preset_params(2));
            const std::vector<uint8_t> f = encode(s, 1, 24, ofr_preset_params(2));
            CHECK(has_post2_block(f));
            CHECK(f.size() < f_src.size() + f_src.size() / 50);
            CHECK(decode_all(f) == s);
        }
    }

    // unsigned sample types (8/16/24/32-bit) and narrow vs full-range 32-bit
    for (int bps : {8, 16, 24, 32}) {
        const std::vector<int32_t> s = make_gap(false, 1, bps == 32 ? 16 : bps, 2.3, 3000);
        OFR_EncodeParams p = ofr_preset_params(2);
        p.unsigned_samples = true;
        p.remap = true;
        const std::vector<uint8_t> f = encode(s, 1, bps, p);
        CHECK(has_post2_block(f));
        CHECK(decode_all(f) == s);
    }
    {
        // full 32-bit span (>= 2^28) must be skipped cleanly and stay byte-identical
        std::vector<int32_t> wide(2000);
        for (size_t i = 0; i < wide.size(); i++) {
            int32_t base = (int32_t)(rng.next() % 800000000u) - 400000000;
            wide[i] = (int32_t)std::llround((double)base * 2.3);
        }
        OFR_EncodeParams off = ofr_preset_params(2);
        off.remap = false;
        OFR_EncodeParams on = off;
        on.remap = true;
        const std::vector<uint8_t> f_off = encode(wide, 1, 32, off);
        const std::vector<uint8_t> f_on = encode(wide, 1, 32, on);
        CHECK(!has_post2_block(f_on));
        CHECK(f_on == f_off);
        CHECK(decode_all(f_on) == wide);
    }

    // signal without gaps: switch ON and switch OFF must produce byte-identical output
    {
        std::vector<int32_t> dense(4000);
        for (size_t i = 0; i < 4000; i++) dense[i] = (int32_t)(i % 501) - 250; // every integer in [-250..250] present
        OFR_EncodeParams off = ofr_preset_params(2);
        off.remap = false;
        OFR_EncodeParams on = off;
        on.remap = true;
        const std::vector<uint8_t> f_off = encode(dense, 1, 16, off);
        const std::vector<uint8_t> f_on = encode(dense, 1, 16, on);
        CHECK(!has_post2_block(f_on));
        CHECK(f_on == f_off);

        // also check Float encoder output is byte-identical regardless of remap switch
        std::vector<float> flt(2000);
        for (size_t i = 0; i < flt.size(); i++) flt[i] = std::sin((float)i * 0.05f) * 2.3f;
        std::vector<uint8_t> flt_off, flt_on;
        CHECK(ofr_encode_float(flt.data(), flt.size(), 1, 44100, off, flt_off));
        CHECK(ofr_encode_float(flt.data(), flt.size(), 1, 44100, on, flt_on));
        CHECK(flt_on == flt_off);
    }
}

// build a self-contained DualStream (.ofs) + correction (.ofc) pair without the official tools
struct SyntheticDualStream {
    std::vector<uint8_t> ofs;
    std::vector<uint8_t> ofc;
};

static uint32_t ds_zigzag(int32_t v) {
    return (v >= 0) ? ((uint32_t)v << 1) : (((0u - (uint32_t)v) << 1) - 1u);
}

static void encode_step_entry(OFR_RangeEncoder& enc, OFR_ModelContext& ctx, int32_t& prev2, int32_t& prev1, int32_t step) {
    int32_t delta = (int32_t)((uint32_t)step - (uint32_t)prev1 * 2u + (uint32_t)prev2);
    uint32_t raw = ds_zigzag(delta);
    uint32_t sym = 0;
    if (raw >= 2u) {
        while ((1u << (sym + 1u)) <= raw) sym++;
    }
    enc.encode_symbol(ctx, sym);
    uint32_t width = (sym == 0) ? 1u : sym;
    uint32_t extra = (sym == 0) ? raw : (raw - (1u << sym));
    enc.encode_split(width, extra);
    prev2 = prev1;
    prev1 = step;
}

static void encode_slow_ent_sample(OFR_RangeEncoder& enc, OFR_ModelContext& master, double& var,
                                   double weight, double weight2, uint32_t bit_depth, int32_t residual) {
    uint32_t raw_val = ds_zigzag(residual);
    uint32_t u6 = ((uint32_t)(int64_t)var >> 2) & 0x3fffffffu;
    uint32_t u16 = u6 + 1u;
    bool escape = false;
    if (u16 < 0x4001u) {
        uint32_t q = raw_val / u16;
        if (q < 31u) {
            enc.encode_symbol(master, q);
            enc.encode_uniform(u16, raw_val - q * u16);
        } else {
            enc.encode_symbol(master, 31u);
            u16 *= 31u;
            escape = true;
        }
    } else {
        int lg = 0;
        while ((1u << (lg + 1)) <= u16) lg++;
        uint32_t sym2 = raw_val >> lg;
        if (sym2 < 31u) {
            enc.encode_symbol(master, sym2);
            enc.encode_bits((uint32_t)lg, raw_val & ((1u << lg) - 1u));
        } else {
            enc.encode_symbol(master, 31u);
            u16 = 0x1fu << lg;
            escape = true;
        }
    }
    if (escape) {
        int new_bits = 0;
        while ((1u << (new_bits + 1)) <= u16) new_bits++;
        int total_bits = 0;
        while ((1u << (total_bits + 1)) <= raw_val) total_bits++;
        enc.encode_uniform(bit_depth - (uint32_t)new_bits, (uint32_t)(total_bits - new_bits));
        enc.encode_bits((uint32_t)total_bits, raw_val - (1u << total_bits));
    }
    var = var * weight + (double)(uint64_t)raw_val * weight2;
}

static void encode_corr_uniform(OFR_RangeEncoder& enc, int32_t step, int32_t wrapped_idx, int32_t corr) {
    if (step & 1) {
        if (step != 1) enc.encode_uniform((uint32_t)step, (uint32_t)(corr + (step >> 1)));
    } else if ((wrapped_idx & 1) == 0) {
        enc.encode_uniform((uint32_t)step + 1u, (uint32_t)(corr + (step >> 1)));
    } else if (step >= 4) {
        enc.encode_uniform((uint32_t)step - 1u, (uint32_t)(corr + (step >> 1) - 1));
    }
}

static void encode_corr_predicted(OFR_RangeEncoder& enc, OFR_ModelContext& ctx,
                                  OFR_DualStreamCorrPred& pred_state, int32_t step, int32_t corr) {
    int32_t pred = pred_state.predict_and_advance();
    if (step != 1) {
        uint32_t m = (uint32_t)step | 1u;
        uint32_t raw = ds_zigzag((int32_t)((uint32_t)corr - (uint32_t)pred));
        uint32_t q = raw / m;
        uint32_t r = raw % m;
        if (q < 15u) {
            enc.encode_symbol(ctx, q);
        } else {
            enc.encode_symbol(ctx, 15u);
            uint32_t rem = q - 15u;
            uint32_t k = 0;
            if (rem >= 2u) {
                while ((1u << (k + 1u)) <= rem) k++;
            }
            enc.encode_bits(5, k);
            uint32_t width = (k == 0) ? 1u : k;
            uint32_t extra = (k == 0) ? rem : (rem - (1u << k));
            enc.encode_split(width, extra);
        }
        enc.encode_uniform(m, r);
    }
    pred_state.update(corr);
}

static SyntheticDualStream make_synthetic_dualstream(const std::vector<int32_t>& samples, int channels, int bps,
                                                     uint32_t block_frames, bool pred_mode) {
    SyntheticDualStream out;
    const uint8_t sample_type = (bps == 24) ? 5 : 3;
    const uint32_t total_frames = (uint32_t)(samples.size() / (size_t)channels);
    std::vector<OFR_EncodedBlock> blocks;
    const int32_t step_cycle[] = {1, 2, 3, 4, 5, 8, 2, 7, 12, 1};

    for (uint32_t off = 0; off < total_frames; off += block_frames) {
        uint32_t nf = std::min(block_frames, total_frames - off);
        uint32_t nv = nf * (uint32_t)channels;
        const int32_t* blk = samples.data() + (size_t)off * (size_t)channels;

        int mn[2] = {INT32_MAX, INT32_MAX}, mx[2] = {INT32_MIN, INT32_MIN};
        for (uint32_t i = 0; i < nf; i++) {
            for (int c = 0; c < channels; c++) {
                mn[c] = std::min(mn[c], blk[i * (uint32_t)channels + (uint32_t)c]);
                mx[c] = std::max(mx[c], blk[i * (uint32_t)channels + (uint32_t)c]);
            }
        }
        int data_bits = (channels == 2) ? ofr_bitlen(std::min(mn[0], mn[1]), std::max(mx[0], mx[1]))
                                        : ofr_bitlen(mn[0], mx[0]);
        int shift = 32 - data_bits;

        OFR_RangeEncoder enc;
        const uint32_t mask = (bps == 32) ? 0xffffffffu : ((1u << bps) - 1u);
        for (int c = 0; c < channels; c++) {
            enc.encode_split((uint32_t)bps, (uint32_t)mn[c] & mask);
            enc.encode_split((uint32_t)bps, (uint32_t)mx[c] & mask);
            enc.encode_bits(1, 0);   // identity post=1
        }

        // pred=4 LPC params + step schedule
        const uint32_t lpc_w = 100;
        enc.encode_bits(12, lpc_w - 2);
        enc.encode_bits(3, 0);   // update_interval = DAT_00326238[0] = 32
        enc.encode_bits(5, 0);   // order = DAT_00326220[0] = 12 (stereo right_order = 4)

        const uint32_t wp = 16;
        enc.encode_uniform(4096, wp - 1);
        uint32_t sched_cnt = (nf + wp - 1) / wp;
        std::vector<int32_t> stL(sched_cnt), stR(sched_cnt);
        OFR_ModelContext ctx32;
        ctx32.init(32, 0x8000);
        int32_t p2L = 1, p1L = 1, p2R = 1, p1R = 1;
        for (uint32_t i = 0; i < sched_cnt; i++) {
            stL[i] = step_cycle[i % 10];
            encode_step_entry(enc, ctx32, p2L, p1L, stL[i]);
            if (channels == 2) {
                stR[i] = step_cycle[(i + 3) % 10];
                encode_step_entry(enc, ctx32, p2R, p1R, stR[i]);
            }
        }

        // run forward quantized DPCM + correction encoder
        OFR_RangeEncoder cenc;
        cenc.cache = pred_mode ? 0x11 : 0x10;
        OFR_ModelContext corr_ctx;
        OFR_DualStreamCorrPred cpredL, cpredR;
        if (pred_mode) {
            corr_ctx.init(16, 0x8000);
            cpredL.init(wp);
            cpredR.init(wp);
        }

        std::vector<int32_t> residuals(nv);
        OFR_Predictor mono_lpc;
        OFR_PredictorStereo_Inner stereo_lpc;
        if (channels == 1) mono_lpc.init(12, 32, ((double)lpc_w - 1.0) / (double)lpc_w);
        else stereo_lpc.init(((double)lpc_w - 1.0) / (double)lpc_w, 12, 8, 32);

        uint32_t sidx = 0;
        int32_t curL = 1, curR = 1;
        for (uint32_t i = 0; i < nf; i++) {
            if (i % wp == 0 && sidx < sched_cnt) {
                curL = stL[sidx];
                if (channels == 2) curR = stR[sidx];
                sidx++;
            }
            if (channels == 1) {
                int32_t target = blk[i];
                int32_t qidx = round_to_int32_cvtsd2si((double)target / (double)curL);
                int32_t p_idx = round_to_int32_cvtsd2si(mono_lpc.predict() / (double)curL);
                int32_t res = shl_wrap((int32_t)((uint32_t)qidx - (uint32_t)p_idx), shift) >> shift;
                int32_t wrapped = shl_wrap((int32_t)((uint32_t)p_idx + (uint32_t)res), shift) >> shift;
                int32_t recon = (int32_t)((uint32_t)curL * (uint32_t)wrapped);
                mono_lpc.update((double)recon);
                residuals[i] = res;
                int32_t corr = (int32_t)((uint32_t)target - (uint32_t)recon);
                if (pred_mode) encode_corr_predicted(cenc, corr_ctx, cpredL, curL, corr);
                else encode_corr_uniform(cenc, curL, wrapped, corr);
            } else {
                int32_t tL = blk[2 * i], tR = blk[2 * i + 1];
                int32_t qL = round_to_int32_cvtsd2si((double)tL / (double)curL);
                int32_t pL = round_to_int32_cvtsd2si(stereo_lpc.predictLeft() / (double)curL);
                int32_t rL = shl_wrap((int32_t)((uint32_t)qL - (uint32_t)pL), shift) >> shift;
                int32_t wL = shl_wrap((int32_t)((uint32_t)pL + (uint32_t)rL), shift) >> shift;
                int32_t reconL = (int32_t)((uint32_t)curL * (uint32_t)wL);
                stereo_lpc.updateLeft((double)reconL);
                residuals[2 * i] = rL;
                int32_t corrL = (int32_t)((uint32_t)tL - (uint32_t)reconL);
                if (pred_mode) encode_corr_predicted(cenc, corr_ctx, cpredL, curL, corrL);
                else encode_corr_uniform(cenc, curL, wL, corrL);

                int32_t qR = round_to_int32_cvtsd2si((double)tR / (double)curR);
                int32_t pR = round_to_int32_cvtsd2si(stereo_lpc.predictRight() / (double)curR);
                int32_t rR = shl_wrap((int32_t)((uint32_t)qR - (uint32_t)pR), shift) >> shift;
                int32_t wR = shl_wrap((int32_t)((uint32_t)pR + (uint32_t)rR), shift) >> shift;
                int32_t reconR = (int32_t)((uint32_t)curR * (uint32_t)wR);
                stereo_lpc.updateRight((double)reconR);
                residuals[2 * i + 1] = rR;
                int32_t corrR = (int32_t)((uint32_t)tR - (uint32_t)reconR);
                if (pred_mode) encode_corr_predicted(cenc, corr_ctx, cpredR, curR, corrR);
                else encode_corr_uniform(cenc, curR, wR, corrR);
            }
        }
        cenc.flush();

        // ent=2 (slow) residual stream
        const uint32_t ent_w = 32;
        enc.encode_uniform(4096, ent_w - 2);
        OFR_ModelContext master;
        master.init(32, 0x8000);
        double weight = (double)(ent_w - 1) / (double)ent_w;
        double weight2 = 1.0 - weight;
        double varL = 0.0, varR = 0.0;
        for (uint32_t i = 0; i < nv; i++) {
            double& v = (channels == 2 && (i & 1)) ? varR : varL;
            encode_slow_ent_sample(enc, master, v, weight, weight2, (uint32_t)data_bits, residuals[i]);
        }
        enc.flush();

        // pack COMP block (post=1, pred=4, ent=2 -> reserved = 1 | (4<<6) | (2<<11))
        std::vector<uint8_t> body;
        ofr_put32(body, nv);
        body.push_back(sample_type);
        body.push_back((uint8_t)(channels - 1));
        uint16_t reserved = (uint16_t)(1u | (4u << 6) | (2u << 11));
        body.push_back((uint8_t)(reserved & 0xff));
        body.push_back((uint8_t)(reserved >> 8));
        body.push_back(0);
        body.insert(body.end(), enc.out.begin(), enc.out.end());

        OFR_EncodedBlock eb;
        const char* comp_tag = "COMP";
        eb.comp.insert(eb.comp.end(), comp_tag, comp_tag + 4);
        ofr_put32(eb.comp, (uint32_t)(body.size() + 4));
        ofr_put32(eb.comp, ofr_crc32(body.data(), body.size()));
        eb.comp.insert(eb.comp.end(), body.begin(), body.end());
        blocks.push_back(std::move(eb));

        // pack CORR block
        const char* corr_tag = "CORR";
        out.ofc.insert(out.ofc.end(), corr_tag, corr_tag + 4);
        ofr_put32(out.ofc, (uint32_t)(cenc.out.size() + 4));
        ofr_put32(out.ofc, ofr_crc32(cenc.out.data(), cenc.out.size()));
        out.ofc.insert(out.ofc.end(), cenc.out.begin(), cenc.out.end());
    }

    ofr_assemble_file(false, samples.size(), sample_type, channels, 44100, blocks, out.ofs, {}, {});
    return out;
}

// round-trip, seek, truncation, bit-damage and mismatch tests for DualStream .ofc files
void test_ofc_correction() {
    Rng rng(777);
    for (int ch : {1, 2}) {
        for (int bps : {16, 24}) {
            std::vector<int32_t> s = make_signal(2400, ch, bps, (uint32_t)(ch * 100 + bps));
            for (bool pred_mode : {false, true}) {
                SyntheticDualStream ds = make_synthetic_dualstream(s, ch, bps, 800, pred_mode);

                // lossless round-trip with .ofc
                ofrdecomp::Decoder d{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(ds.ofc)};
                CHECK(d.readAll() == s);
                CHECK(!d.hadRecoverableErrors());

                // seek across blocks with .ofc
                CHECK(d.seekable());
                std::vector<int32_t> slice(200 * (size_t)ch);
                for (int64_t frame : {1700, 100, 900, 2100}) {
                    CHECK(d.seek(frame));
                    CHECK(d.read(slice, 200) == 200);
                    CHECK(memcmp(slice.data(), &s[(size_t)frame * (size_t)ch], slice.size() * 4) == 0);
                }

                // without .ofc the lossy stream decodes cleanly without errors
                ofrdecomp::Decoder lossy{std::span<const uint8_t>(ds.ofs)};
                std::vector<int32_t> lossy_out = lossy.readAll();
                CHECK(lossy_out.size() == s.size() && !lossy.hadRecoverableErrors());

                // truncated .ofc at every structural boundary: never crash or read OOB, always flagged
                const size_t cuts[] = {0, 1, 4, 7, 8, 11, 12, 13, 14, 16, ds.ofc.size() / 4, ds.ofc.size() / 2, ds.ofc.size() - 1};
                for (size_t cut : cuts) {
                    if (cut >= ds.ofc.size()) continue;
                    std::vector<uint8_t> trunc(ds.ofc.begin(), ds.ofc.begin() + (long)cut);
                    ofrdecomp::Decoder td{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(trunc)};
                    bool threw = false;
                    std::vector<int32_t> out;
                    try { out = td.readAll(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
                    CHECK(threw || td.hadRecoverableErrors() || out.size() < s.size());
                }

                // random single-bit corruptions inside .ofc
                for (int round = 0; round < 30; round++) {
                    std::vector<uint8_t> bad = ds.ofc;
                    size_t pos = rng.next() % bad.size();
                    bad[pos] ^= (uint8_t)(1u << (rng.next() % 8));
                    ofrdecomp::Decoder bd{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(bad)};
                    bool threw = false;
                    std::vector<int32_t> out;
                    try { out = bd.readAll(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
                    CHECK(threw || bd.hadRecoverableErrors() || out.size() < s.size());
                }

                // bad magic, bogus sizes and incompatible version bytes
                {
                    std::vector<uint8_t> bad_magic = ds.ofc;
                    bad_magic[0] = 'X';
                    ofrdecomp::Decoder bd{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(bad_magic)};
                    bool threw = false;
                    try { bd.readAll(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
                    CHECK(threw && bd.hadRecoverableErrors());
                }
                for (uint32_t bogus_sz : {0u, 4u, 0xffffffffu}) {
                    std::vector<uint8_t> bad_sz = ds.ofc;
                    bad_sz[4] = (uint8_t)(bogus_sz & 0xff);
                    bad_sz[5] = (uint8_t)((bogus_sz >> 8) & 0xff);
                    bad_sz[6] = (uint8_t)((bogus_sz >> 16) & 0xff);
                    bad_sz[7] = (uint8_t)((bogus_sz >> 24) & 0xff);
                    ofrdecomp::Decoder bd{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(bad_sz)};
                    bool threw = false;
                    try { bd.readAll(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
                    CHECK(threw || bd.hadRecoverableErrors());
                }
                for (uint8_t bad_ver : {uint8_t(0x00), uint8_t(0x0f), uint8_t(0x12), uint8_t(0xff)}) {
                    std::vector<uint8_t> bv = ds.ofc;
                    bv[12] = bad_ver;
                    ofrdecomp::Decoder bd{std::span<const uint8_t>(ds.ofs), std::span<const uint8_t>(bv)};
                    std::vector<int32_t> out;
                    try { out = bd.readAll(); } catch (const ofrdecomp::DecodeError&) {}
                    CHECK(bd.hadRecoverableErrors());
                }
            }
        }
    }

    // mismatched .ofc: fewer CORR blocks than COMP blocks, and opposite mode/channel pair
    std::vector<int32_t> s_mono = make_signal(2400, 1, 16, 11);
    std::vector<int32_t> s_other = make_signal(800, 2, 16, 22);
    SyntheticDualStream ds_long = make_synthetic_dualstream(s_mono, 1, 16, 800, false);
    SyntheticDualStream ds_short = make_synthetic_dualstream(s_other, 2, 16, 800, true);
    ofrdecomp::Decoder md{std::span<const uint8_t>(ds_long.ofs), std::span<const uint8_t>(ds_short.ofc)};
    bool threw = false;
    std::vector<int32_t> out;
    try { out = md.readAll(); } catch (const ofrdecomp::DecodeError&) { threw = true; }
    CHECK(threw || md.hadRecoverableErrors() || out.size() < s_mono.size());

    // random bit-flips in the .ofs itself paired with a valid .ofc (exercises step <= 0 / overflow guards)
    for (int round = 0; round < 30; round++) {
        std::vector<uint8_t> bad_ofs = ds_long.ofs;
        size_t pos = 40 + rng.next() % (bad_ofs.size() - 40);
        bad_ofs[pos] ^= (uint8_t)(1u << (rng.next() % 8));
        try {
            ofrdecomp::Decoder bd{std::span<const uint8_t>(bad_ofs), std::span<const uint8_t>(ds_long.ofc)};
            bd.readAll();
        } catch (const ofrdecomp::DecodeError&) {}
    }
}

void test_dualstream_encoder() {
    auto check_pair = [](const std::vector<int32_t>& s, int ch, int bps, const OFR_DualStreamParams& p,
                         bool with_corr, bool expect_lossless_without_corr = false) {
        std::vector<uint8_t> ofs, ofc;
        std::vector<int32_t> recon;
        const uint64_t frames = s.size() / (size_t)ch;
        CHECK(ofr_encode_dualstream(s.data(), frames, ch, 44100, bps, p, ofs,
                                    with_corr ? &ofc : nullptr, {}, {}, &recon));
        CHECK(recon.size() == s.size());

        // lossy decode must match the encoder's own reconstruction bit for bit
        ofrdecomp::Decoder d_lossy{std::span<const uint8_t>(ofs)};
        std::vector<int32_t> out_lossy = d_lossy.readAll();
        CHECK(!d_lossy.hadRecoverableErrors());
        CHECK(out_lossy == recon);
        if (expect_lossless_without_corr) CHECK(out_lossy == s);

        if (with_corr) {
            CHECK(ofc.size() >= 13);
            CHECK(ofc[0] == 'C' && ofc[1] == 'O' && ofc[2] == 'R' && ofc[3] == 'R');
            CHECK(ofc[12] == (p.ans ? 0x11 : 0x10));
            ofrdecomp::Decoder d_corr{std::span<const uint8_t>(ofs), std::span<const uint8_t>(ofc)};
            std::vector<int32_t> out_corr = d_corr.readAll();
            CHECK(!d_corr.hadRecoverableErrors());
            CHECK(out_corr == s);
        }
    };

    // 8, 16, 24 and 32 bits, mono and stereo, plain + correction (0x10) + ans correction (0x11)
    for (int bps : {8, 16, 24, 32}) {
        for (int ch : {1, 2}) {
            std::vector<int32_t> s = make_signal(1200, ch, bps, (uint32_t)(bps * 7 + ch));
            OFR_DualStreamParams p;
            p.unsigned_samples = (bps == 8);
            p.quality = 3.0;
            check_pair(s, ch, bps, p, true);
            p.ans = true;
            check_pair(s, ch, bps, p, true);
            if (bps == 8) {
                p.unsigned_samples = false;
                p.ans = false;
                check_pair(s, ch, bps, p, true);
            }
        }
    }

    // silence, constant DC, and full scale (including 32-bit full-scale noise at q=0 with correction)
    for (int ch : {1, 2}) {
        OFR_DualStreamParams p;
        p.quality = 0.0;
        std::vector<int32_t> silence((size_t)(1000 * ch), 0);
        check_pair(silence, ch, 16, p, true, true);

        std::vector<int32_t> dc((size_t)(1000 * ch), 12345);
        check_pair(dc, ch, 16, p, true, true);

        std::vector<int32_t> full16((size_t)(1000 * ch));
        for (size_t i = 0; i < full16.size(); i++) full16[i] = (i & 1) ? 32767 : -32768;
        check_pair(full16, ch, 16, p, true);
        p.ans = true;
        check_pair(full16, ch, 16, p, true);
    }
    {
        Rng rng(99);
        std::vector<int32_t> full32(2000);
        for (int32_t& v : full32) v = (int32_t)((rng.next() << 8) ^ rng.next());
        OFR_DualStreamParams p;
        p.quality = 0.0;
        check_pair(full32, 1, 32, p, true);
        p.ans = true;
        check_pair(full32, 1, 32, p, true);
    }

    // very short files: 0, 1, weight_param - 1 (124), weight_param (125), weight_param + 1 (126)
    for (uint64_t n : {0ull, 1ull, 124ull, 125ull, 126ull}) {
        for (int ch : {1, 2}) {
            std::vector<int32_t> s = make_signal(n, ch, 16, (uint32_t)(n + (uint64_t)ch * 100));
            OFR_DualStreamParams p;
            p.quality = 3.0;
            check_pair(s, ch, 16, p, true);
            p.ans = true;
            check_pair(s, ch, 16, p, true);
        }
    }

    // step 1 (very high quality): lossy output must already equal original without correction
    for (int ch : {1, 2}) {
        std::vector<int32_t> s = make_signal(1500, ch, 16, 42);
        OFR_DualStreamParams p;
        p.quality = 50.0;
        check_pair(s, ch, 16, p, true, true);
        p.ans = true;
        check_pair(s, ch, 16, p, true, true);
    }

    // several blocks + seeking (both lossy and corrected) + thread determinism
    for (bool ans : {false, true}) {
        std::vector<int32_t> s = make_signal(3600, 2, 16, 77);
        OFR_DualStreamParams p;
        p.quality = 2.5;
        p.ans = ans;
        p.block_frames = 1000;
        p.threads = 1;
        std::vector<uint8_t> ofs1, ofc1, ofs4, ofc4;
        std::vector<int32_t> recon1, recon4;
        CHECK(ofr_encode_dualstream(s.data(), 3600, 2, 44100, 16, p, ofs1, &ofc1, {}, {}, &recon1));
        p.threads = 4;
        CHECK(ofr_encode_dualstream(s.data(), 3600, 2, 44100, 16, p, ofs4, &ofc4, {}, {}, &recon4));
        CHECK(ofs1 == ofs4 && ofc1 == ofc4 && recon1 == recon4);

        ofrdecomp::Decoder d{std::span<const uint8_t>(ofs1), std::span<const uint8_t>(ofc1)};
        CHECK(d.seek(2345));
        std::vector<int32_t> tail_out = d.readAll();
        CHECK(tail_out.size() == (3600 - 2345) * 2);
        CHECK(std::equal(tail_out.begin(), tail_out.end(), s.begin() + 2345 * 2));
    }

    // --bitrate control loop (single and multi-block, with/without ans, thread determinism, FP isolation)
    {
        Rng rng(2026);
        const uint64_t frames = 30000;
        std::vector<int32_t> s((size_t)(frames * 2));
        double yl = 0.0, yr = 0.0;
        for (uint64_t i = 0; i < frames; i++) {
            yl = 0.6 * yl + (double)((int32_t)(rng.next() % 24001) - 12000);
            yr = 0.6 * yr + (double)((int32_t)(rng.next() % 24001) - 12000);
            s[(size_t)(i * 2)] = std::clamp((int32_t)yl, -32768, 32767);
            s[(size_t)(i * 2 + 1)] = std::clamp((int32_t)yr, -32768, 32767);
        }
        OFR_DualStreamParams p;
        p.bitrate_kbps = 350.0;
        p.block_frames = 12000;
        p.threads = 1;
        std::vector<uint8_t> ofs1, ofc1, ofs4, ofc4, ofs_fp, ofc_fp;
        CHECK(ofr_encode_dualstream(s.data(), frames, 2, 44100, 16, p, ofs1, &ofc1));
        p.threads = 4;
        CHECK(ofr_encode_dualstream(s.data(), frames, 2, 44100, 16, p, ofs4, &ofc4));
        CHECK(ofs1 == ofs4 && ofc1 == ofc4);

        const double dur = (double)frames / 44100.0;
        const double actual_kbps = (double)ofs1.size() * 8.0 / dur / 1000.0;
        CHECK(std::abs(actual_kbps - 350.0) < 25.0);

        ofrdecomp::Decoder dc{std::span<const uint8_t>(ofs1), std::span<const uint8_t>(ofc1)};
        CHECK(dc.readAll() == s && !dc.hadRecoverableErrors());

        OFR_DualStreamParams pq;
        pq.quality = 3.0004;
        std::vector<uint8_t> q_norm, q_fp;
        CHECK(ofr_encode_dualstream(s.data(), 1000, 2, 44100, 16, pq, q_norm));
        std::fesetround(FE_UPWARD);
        CHECK(ofr_encode_dualstream(s.data(), 1000, 2, 44100, 16, pq, q_fp));
        CHECK(ofr_encode_dualstream(s.data(), frames, 2, 44100, 16, p, ofs_fp, &ofc_fp));
        std::fesetround(FE_TONEAREST);
        CHECK(q_fp == q_norm);
        CHECK(ofs_fp == ofs1 && ofc_fp == ofc1);

        p.ans = true;
        check_pair(s, 2, 16, p, true);
    }

    // modern C++ API Encoder::encodeDualStream + head/tail + invalid parameter rejection
    {
        std::vector<int32_t> s = make_signal(2000, 2, 16, 55);
        std::vector<uint8_t> head = {'H', 'E', 'A', 'D'}, tail = {'T', 'A', 'I', 'L'};
        ofrdecomp::DualStreamOptions opt;
        opt.quality = 4.0;
        opt.correction = true;
        ofrdecomp::DualStreamResult res = ofrdecomp::Encoder::encodeDualStream(s, 2, 44100, 16, opt, head, tail);
        CHECK(!res.stream.empty() && !res.correction.empty());

        ofrdecomp::Decoder d{std::span<const uint8_t>(res.stream), std::span<const uint8_t>(res.correction)};
        CHECK(std::equal(d.head().begin(), d.head().end(), head.begin(), head.end()));
        CHECK(d.readAll() == s);
        CHECK(std::equal(d.tail().begin(), d.tail().end(), tail.begin(), tail.end()));

        auto expect_reject = [&](int ch, uint32_t sr, int bps, OFR_DualStreamParams bad) {
            std::vector<uint8_t> out;
            CHECK(!ofr_encode_dualstream(s.data(), 100, ch, sr, bps, bad, out));
        };
        OFR_DualStreamParams bad;
        expect_reject(3, 44100, 16, bad);
        expect_reject(1, 44100, 12, bad);
        bad.quality = -1.0; expect_reject(1, 44100, 16, bad);
        bad = OFR_DualStreamParams(); bad.bitrate_kbps = -10.0; expect_reject(1, 44100, 16, bad);
        bad = OFR_DualStreamParams(); bad.bitrate_kbps = 256.0; expect_reject(1, 0, 16, bad);
        bad = OFR_DualStreamParams(); bad.weight_param = 0; expect_reject(1, 44100, 16, bad);
        bad = OFR_DualStreamParams(); bad.weight_param = 4097; expect_reject(1, 44100, 16, bad);
        bad = OFR_DualStreamParams(); bad.ent = 3; expect_reject(1, 44100, 16, bad);

        bool threw = false;
        try {
            ofrdecomp::DualStreamOptions bopt;
            bopt.quality = -2.0;
            (void)ofrdecomp::Encoder::encodeDualStream(s, 2, 44100, 16, bopt);
        } catch (const ofrdecomp::EncodeError&) { threw = true; }
        CHECK(threw);
    }
}

void test_rounding_helpers() {
    CHECK(round_to_int32_cvtsd2si(0.5) == 0);
    CHECK(round_to_int32_cvtsd2si(1.5) == 2);
    CHECK(round_to_int32_cvtsd2si(2.5) == 2);
    CHECK(round_to_int32_cvtsd2si(-2.5) == -2);
    CHECK(round_to_int32_cvtsd2si(3e9) == INT32_MIN);
    CHECK(round_to_int32_cvtsd2si(-3e9) == INT32_MIN);
    CHECK(round_to_int32_cvtsd2si(std::nan("")) == INT32_MIN);
    CHECK(round_to_int32_cvtsd2si(INFINITY) == INT32_MIN);
    CHECK(trunc_to_int32_cvttsd2si(-1.9) == -1);
    CHECK(trunc_to_int32_cvttsd2si(1e10) == INT32_MIN);
    CHECK(trunc_to_int64_cvttsd2si(1e30) == INT64_MIN);
    CHECK(ofr_crc32((const uint8_t*)"123456789", 9) == 0xCBF43926u);
}

// the caller's floating point environment must not leak into the output
void test_fp_environment() {
    std::vector<int32_t> s = make_signal(3000, 2, 16);
    OFR_EncodeParams p;
    p.pred = 3;
    std::vector<uint8_t> expected = encode(s, 2, 16, p);

    std::fesetround(FE_UPWARD);
    std::vector<uint8_t> file = encode(s, 2, 16, p);
    std::vector<int32_t> out = decode_all(expected);
    std::fesetround(FE_TONEAREST);
    CHECK(file == expected);
    CHECK(out == s);
}

// files from the official encoder, with the checksum of what the official decoder returns
void test_official_files() {
    struct Known { const char* name; const char* md5; };
    const Known files[] = {
        {"sine_mono.ofr", "4c820520d7faa9b2e11c76e9c4d2d7c7"},
        {"test_stereo.ofr", "63c303b47bda85ba2a0029f71cfba1d5"},
    };
    for (const Known& known : files) {
        const std::string path = std::string(OFR_TEST_DIR) + "/" + known.name;
        void* inst = OptimFROG_createInstance();
        const bool opened = OptimFROG_open(inst, path.c_str());
        CHECK(opened);
        if (opened) {
            OptimFROG_Info info{};
            OptimFROG_getInfo(inst, &info);
            const size_t frame_bytes = (size_t)(info.bitspersample / 8) * info.channels;
            std::vector<uint8_t> buf(4096 * frame_bytes);
            MD5 md5;
            sInt32_t got;
            while ((got = OptimFROG_read(inst, buf.data(), 4096)) > 0) md5.update(buf.data(), (size_t)got * frame_bytes);
            uint8_t hash[16];
            md5.finish(hash);
            char hex[33];
            for (int i = 0; i < 16; i++) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
            CHECK(std::string(hex) == known.md5);
        }
        OptimFROG_destroyInstance(inst);
    }
}

} // namespace

int main(int argc, char** argv) {
    struct Test { const char* name; void (*run)(); };
    const Test tests[] = {
        {"official files", test_official_files},
        {"range coder round trip", test_range_coder_roundtrip},
        {"symbol tables", test_symbol_tables},
        {"round trip matrix", test_roundtrip_matrix},
        {"cascades and presets", test_cascades_and_presets},
        {"common step", test_common_step},
        {"edge lengths", test_edge_lengths},
        {"invalid parameters", test_invalid_params},
        {"blocks may switch type", test_blocks_may_switch_type},
        {"search and threads", test_search_and_threads},
        {"unsigned samples", test_unsigned_samples},
        {"float", test_float},
        {"subnormals", test_subnormals},
        {"large float block", test_large_float_block},
        {"large read request", test_large_read_request},
        {"C API", test_c_api},
        {"tags", test_tags},
        {"no descriptor leak", test_no_descriptor_leak},
        {"reader closed once", test_reader_is_closed_once},
        {"seek", test_seek},
        {"modern API", test_modern_api},
        {"corruption", test_corruption},
        {"read after fatal error", test_read_after_fatal_error},
        {"rejected headers", test_rejected_headers},
        {"post processor", test_post_processor},
        {"post2 remap", test_post2_remap},
        {"OFC correction", test_ofc_correction},
        {"DualStream encoder", test_dualstream_encoder},
        {"rounding helpers", test_rounding_helpers},
        {"fp environment", test_fp_environment},
    };
    for (const Test& t : tests) {
        if (argc > 1 && strstr(t.name, argv[1]) == nullptr) continue;
        int before = failures;
        t.run();
        printf("%-28s %s\n", t.name, failures == before ? "ok" : "FAILED");
        fflush(stdout);
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
