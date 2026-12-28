# DualStream (`.ofs`, `pred_type=4`) and correction files (`.ofc`)

Lossy codec on the same container, entropy coders and post-processor as the lossless one. Only the
predictor type is new. An optional companion correction file (`.ofc`) carries the quantization
residual needed to reconstruct the original audio bit-identically.

## Algorithm

Adaptive DPCM in the quantized domain (`FUN_10001f3e0`/`FUN_10001f720` mono,
`FUN_1000201b0`/`FUN_1000206b0` stereo in the v5.100 `ofs` binary). It embeds the regular LPC layer
unchanged (`OFR_Predictor` for mono, `OFR_PredictorStereo_Inner` for stereo) and adds a quantization
step that changes along the block:

```
idx           = wrap_to_data_bits(round(predict() / step) + residual)
reconstructed = step * idx
update(reconstructed)
```

The predictor only ever sees dequantized values, so the encoder and the decoder can't drift apart,
and the `.ofs` stream decodes identically whether or not a correction file is used. Files encoded
with `--ans` (advanced noise shaping) use the exact same `.ofs` bitstream format; noise shaping is
an encode-time choice on the `.ofs` side (and selects mode `0x11` in the `.ofc` file).

## Step schedule

Each block carries a second-order predicted schedule of steps (`FUN_10001f3e0` mono,
`FUN_1000201b0` stereo). A 12-bit uniform value gives `weight_param = val + 1`, the interval in
frames between schedule entries. Deltas are coded with an exp-Golomb and zigzag scheme through a
32-symbol adaptive tree (`OFR_ModelContext(32, 0x8000)`). Stereo interleaves two independent
schedules in one shared context.

## Post-processor

In `FUN_100024a50` (`0x100024b87`–`0x100024c0e`), the `full_range_clamp` flag passed to
`post_type=1` (`FUN_10002cc50` mono, `FUN_10002d0f0` stereo) is
`(pred_type == 4) && (corr_stream == nullptr)`:

- **Without a correction stream** (`clamp = true`):
  - after the range reduction (`FUN_10002cc60` mono, `FUN_10002d110` stereo), `min` and `max` are
    widened to the full range of the sample type, `[-2^(b-1), 2^(b-1) - 1]`, because quantization
    can legitimately overshoot the source's exact range by a fraction of a step;
  - identity channels (`mult == 1 && offset == 0`) are clamped to that range (`FUN_10002ce30` mono,
    `FUN_10002d450` stereo), which lossless identity blocks never are.
- **With a correction stream** (`clamp = false`):
  - `post_type=1` keeps the stored `min`/`max` and leaves identity channels untouched, matching the
    lossless predictor types (`pred_type` 1–3).
- `post_type=2` (`FUN_10002eac0`) does not take a clamp flag and behaves the same either way.

## Correction files (`.ofc`)

All addresses below refer to the official macOS x86_64 `ofs` v5.100 binary.

### Opening and missing-file behavior

- `--correction` is parsed in `FUN_100032a60` (`0x1000335bb`–`0x1000335dc`), setting flag byte
  `[opts + 0x84] = 1`.
- In the `--decode` driver `FUN_1000359a0` (`0x100035a1b`–`0x100035a9e`, and identically in
  `FUN_1000364c0` at `0x10003653b`–`0x1000365bd`), when `--correction` is set, the input filename is
  copied and its final character is overwritten with `'c'` (`0x63`, turning `x.ofs` into `x.ofc`).
  Both paths are passed to `FUN_1000262a0`.
- `FUN_1000262a0` (`0x1000262a0`–`0x10002643b`) allocates a stream reader at `[this + 0x19178]` and
  opens the `.ofc` file via `FUN_10000d150`. If opening fails, its catch handler
  (`0x100026387`–`0x100026417`) prints `\nWarning: could not open correction file <%s>!\n`
  (`0x10003d6f4`) to `stderr`, deletes the reader, sets `[this + 0x19178] = nullptr`, and falls
  through to `FUN_100025b40` (normal lossy decoding of the `.ofs` file).
- `FUN_100026dd0` (`0x100026de0`–`0x100026e07`) closes and frees `[this + 0x19178]`.

### Container layout per `COMP` block

- An `.ofc` file has no file-level header (`FUN_1000262a0` and `FUN_100025b40` read nothing from
  `[this + 0x19178]` on open).
- In `FUN_100026440` (`read()`, `0x1000264a5`–`0x100026554`), whenever a new `COMP` block is about
  to be opened and `[this + 0x19178] != nullptr`, 12 bytes are read from the `.ofc` stream before
  reading the `COMP` header:
  - 4 bytes little-endian magic `0x52524f43` (`"CORR"`); a mismatch throws (`0x100026879`).
  - 4 bytes little-endian block size (`size`, the byte count following this field, including the
    4-byte CRC).
  - 4 bytes little-endian CRC32 (skipped by `ofs` during decode just like `COMP`'s CRC; inferred as
    zlib CRC32 over the `size - 4` payload bytes and verified empirically against `ofs`-produced
    single-block and multi-block `.ofc` files).
- Each `COMP` block in `.ofs` pairs 1-to-1 with one `CORR` block in `.ofc`.
- At the end of a block (`FUN_100025590`, `0x10002561a`–`0x100025649`), `FUN_10002baf0`
  (`normalize()`) flushes the correction range coder before destroying it, advancing the `.ofc`
  stream to the next `CORR` tag.
- `FUN_100026900` (`seek`) does not touch `[this + 0x19178]`.

### Range coder and mode initialization

- In `FUN_100024a50` (`pred_type == 4`, stereo `0x100024dfc`–`0x10002507c`, mono
  `0x100024f37`–`0x1000250d9`):
  - When `corr_stream != nullptr`, a range coder object (`0x18` bytes, `FUN_10002ba30`) is
    initialized via `FUN_10002ba60(rc_corr, corr_stream)`.
  - `FUN_10002ba60` (`0x10002ba60`–`0x10002baeb`) reads the first byte `ver` (returned in `AL`) and
    second byte `b1`, setting `cache = b1`, `value = b1 >> 1`, `range = 0x80`. Thus the range
    coder's leading byte doubles as the correction mode/version tag:
    - `0x10`: unpredicted mode (mode flag = `0`; observed empirically on plain `ofs --encode --correction`
      files; inferred that the encoder emits `0x10` whenever `--ans` is off).
    - `0x11`: predicted mode (mode flag = `1`; observed empirically on `ofs --encode --ans --correction`
      files; inferred that the encoder emits `0x11` whenever `--ans` is on).
    - Any other value: `ofs` prints `\nIncompatible correction file version 4.507 alpha, exiting now.\n`
      (`0x10003d66e`) and exits (`0x100025496`–`0x1000254c1`).
  - The mode flag is stored in `[mono + 0x42c88]` / `[stereo + 0x65cb8]`, and the range coder
    pointer is installed via `FUN_10001f3b0` (`[mono + 0x82ca8]`) / `FUN_100020170`
    (`[stereo + 0xa5cd8]`).
- On the first `decode()` call of a block, if mode flag == `1` (`0x11`):
  - **Mono** (`FUN_10001f720`, `0x10001f79e`–`0x10001f7f6`):
    - One 2-tap adaptive predictor (`[this + 0x82cb0]`) initialized via
      `FUN_10002a2e0(pred, order=2, interval=weight_param, delay=weight_param, decay=383.0/384.0)`.
      The decay constant at `0x10003d1c0` is exact IEEE-754 `0x3fefeaaaaaaaaaab` (`383.0 / 384.0`).
      `FUN_10002a2e0` zeros the struct, sets `coefs[0] = 1.0`, and sets initial `last_solve = delay = weight_param`.
    - One 16-symbol adaptive tree context (`[this + 0x833b0]`) initialized via
      `FUN_10000c130(ctx, 16, 0x8000)`.
    - One 128-double history ring (`[this + 0x83398]`) initialized via
      `FUN_10001f190(ring, order=2, size=128)` (zeros indices `0..2`, sets `ptr = &buf[2]`).
  - **Stereo** (`FUN_1000206b0`, `0x100020740`–`0x1000207dc`):
    - Two independent 2-tap predictors (`[this + 0xa5ce0]` L, `[this + 0xa63c8]` R) with the same
      parameters (`order=2`, `interval=delay=weight_param`, `decay=383.0/384.0`).
    - One **shared** 16-symbol adaptive tree context (`[this + 0xa6ae0]`) via
      `FUN_10000c130(ctx, 16, 0x8000)`.
    - Two independent 128-double history rings (`[this + 0xa6ab0]` L, `[this + 0xa6ac8]` R) via
      `FUN_10001f190(..., 2, 128)`.
- Mode `0x10` initializes no extra context or predictor.

### Residual decoding and reconstruction

For each sample (mono in `FUN_10001f720`, stereo L then R per frame in `FUN_1000206b0`), the lossy
step runs first: `idx` is computed and wrapped, `reconstructed = step * idx`, and the main LPC
predictor is updated with `(double)reconstructed` (`FUN_100029340` mono; `FUN_1000287f0` /
`FUN_100028b80` stereo). Only then is the correction residual `corr` decoded from `rc_corr` and
added to produce the output sample `reconstructed + corr` (`0x10001ffac` mono; `0x100021167` L and
`0x10002173c` R stereo).

#### Mode `0x10` (direct uniform residual)

Mono: `0x10001fb80`–`0x10001fe45`, `0x10001f831`–`0x10001f9a6`.
Stereo: L `0x100020d30`–`0x100020ff4`, `0x100020826`–`0x100020acc`; R `0x100021320`–`0x1000215d3`,
`0x100020877`–`0x100020b20`.

Because quantization rounds ties to even (`cvtsd2si`), even steps have an extra reachable midpoint
for even `idx` and two fewer reachable values for odd `idx`:

- `step` odd (`step & 1`):
  - `step == 1`: `corr = 0` (nothing read).
  - otherwise: `corr = decode_uniform(step) - (step >> 1)`.
- `step` even (`!(step & 1)`):
  - `idx` even (`!(idx & 1)`): `corr = decode_uniform(step + 1) - (step >> 1)`.
  - `idx` odd (`idx & 1`):
    - `step < 4` (i.e. `step == 2`): `corr = 0` (nothing read).
    - otherwise: `corr = decode_uniform(step - 1) + 1 - (step >> 1)`.

#### Mode `0x11` (predicted residual, `--ans`)

Mono: `0x10001fa4a`–`0x10001ffa7`.
Stereo: L `0x100020bed`–`0x100021159`; R `0x1000211ea`–`0x100021737`.

1. Advance the channel's ring pointer (`ptr++`; when `ptr == buf + 128`, copy `buf[126..127]` to
   `buf[0..1]` and set `ptr = buf + 2`), then write `*ptr = 0.0`.
2. Predict `pred = FUN_100029fd0(corr_pred, ptr)`:
   `round_to_int32_cvtsd2si(ptr[-1] * coefs[0] + ptr[-2] * coefs[1])`.
3. If `step == 1`, `corr = 0` (nothing is read from `rc_corr`, but steps 4–5 still run).
   Otherwise:
   - `M = step | 1`.
   - `q = decode_symbol(corr_ctx)` (16-symbol adaptive tree; shared between L and R in stereo).
   - If `q == 15` (escape): read `k = read_uniform_bits(5)`, `base = (k == 0) ? 0 : (1u << k)`,
     `extra = read_uniform_split(k == 0 ? 1 : k)`, and set `q = 15 + base + extra`.
   - `r = decode_uniform(M)`.
   - `raw = q * M + r`; `delta = (raw >> 1) ^ -(raw & 1)` (zigzag decode).
   - `corr = pred + delta`.
4. Store `*ptr = (double)corr`.
5. Update the channel's 2-tap predictor (`FUN_10002a340`):
   - `counter++`.
   - Update lower-triangular `2x2` covariance `M[i][j] = ptr[-(j+1)] * ptr[-(i+1)] + M[i][j] * decay`
     (`0 <= j <= i < 2`) and correlation `V[k] = ptr[0] * ptr[-k] + V[k] * decay` (`0 <= k <= 2`),
     with `decay = 383.0 / 384.0`.
   - When `counter >= last_solve + interval` (first solve at `2 * weight_param`, then every
     `weight_param` samples), solve via `FUN_10002a020` and set `last_solve = counter`.
   - `FUN_10002a020` + `FUN_100029d70` are the same 8-stride LDLT solver used by `pred_type=3`'s
     final combiner: energy gate `V[0] >= 0.5` (`0x10003cdc8`), near-zero reset `V[0] < 2^-30`
     (`0x10003d258`), LDLT pivot threshold `2^-17` (`0x10003d250`), and singular fallback picking
     the first `k` with `V[0] == V[k + 1]` else `coefs[0] = 1.0`.

## Not implemented

There is no DualStream encoder (neither `.ofs` nor `.ofc`).
