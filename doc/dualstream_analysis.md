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

## DualStream encoder (`/ofs` v5.100)

All addresses below refer to the official macOS x86_64 `ofs` v5.100 binary (image base `0x100000000`).

### Defaults, modes, and options

- **Options defaults** (`FUN_1000071c0` + DualStream ctor `FUN_1000340e0`, CLI parser `FUN_100032a60`):
  - `pred_type = 4`, `post_type = 1`, `ent_type = 2`, `update_interval = 128`, `pred_weight = 256`
    (initial guess raised to `362` at `0x1000082ea` when `--optimize != none`), `ent_weight = 32`.
  - Default quality: `--quality 3.0` (`[opts + 0x90] = 3.0`). Parsed quality is quantized to
    `round(q * 1000.0) / 1000.0` (`0x1000337b4`) and converted to the step divisor
    `factor = exp2(q * 0.5)` (`[opts + 0xa0]`, `0x1000337d7`, default `2^1.5 = 2.8284271247461903`).
  - Maximum ANS inverse-filter gain: `[opts + 0xa8] = 4.0` (`0x4010000000000000`).
  - Accepted formats (`0x100034287`–`0x1000342b5`): `channels` in `{1, 2}`, `sample_type` in
    `{0: UINT8, 3: SINT16, 5: SINT24, 7: SINT32}` (bitmask `0xa9`).
  - Block size (`--seek`, table at `0x1000494b0`): `{10, 20, 40, 120} * 44100` values
    (`441000`, `882000`, `1764000`, `5292000`) for `fast`/`normal`/`slow`/`min`. Default is `normal`
    (`882,000` values = 20 s mono / 10 s stereo at 44.1 kHz).
  - Step interval: fixed `weight_param = 125` (`0x7d`) frames per schedule entry (`0x10000a080` stereo,
    `0x10000a4a0` mono), regardless of sample rate or `--mode`.
- **`--mode`** (`0x100033142`–`0x10003319a`): DualStream accepts only the pure-LPC modes (`0..6`,
  rewriting `pred_type` from `1` to `4`) and selects `(max_order, right_order)` from the `uint16_t`
  tables at `0x100049390` and `0x1000493b0`:
  `fast=(12, 4)`, `normal=(24, 8)` (default), `high=(36, 12)`, `extra=(48, 16)`, `best=(64, 20)`,
  `ultra=(96, 32)`, `insane=(128, 40)`. `--mode` does not alter the step schedule directly.
- **`--optimize`** (`0x100049478`): maps `none`/`fast`/`normal`/`high`/`best` to block-fraction
  divisors `{0, 10, 5, 2, 1}` (default `fast` = `10`, i.e. 1/10 of the block, minimum `4410` values
  centered in the block, `0x100009885`–`0x100009957`).
  - When divisor `!= 0`: `FUN_1000088d0` fits `pred_weight` (range `[16, 2048]`) by running the
    lossless `pred=1` LPC (`FUN_100008330`) on the middle excerpt (`btq` mask `0x10000001a` at
    `0x10000997b` includes bit 4), and `FUN_1000091a0` selects `ent_type` (`1` vs `2`) and
    `ent_weight` on the quantized prediction residuals (`0x10000b334`–`0x10000b366`).
  - When `--optimize none`: keeps fixed `pred_weight = 256`, `ent_weight = 32`, and falls back from
    `ent=2` to `ent=1` on small/low-energy residuals (`0x100009657`, `0x10000b38a`).

### Overlap margins and step schedule generation

- **Cross-block overlap** (`FUN_100034190`, `0x1000345e5`–`0x100034b8f`): the driver allocates
  `0x203a = 8250` `int32_t` values (`0x80e8` bytes = `33 * 125 * 2`) before `samples[0]` and after
  `samples[N - 1]`. Before block 0 and past EOF, margins are zero-filled; across interior block
  boundaries, real neighboring samples are placed in `samples[-8250 .. -1]` and
  `samples[N .. N + 8249]`. Note: `post=1` transforms only `samples[0 .. N - 1]` in place
  (`0x1000014f0`, `0x100002350`), leaving the overlap margins untransformed.
- **Schedule builder** (`FUN_10001ba30` mono, `FUN_10001cf40` stereo):
  - Channels are analyzed **independently** — there is no stereo channel linking in step-size
    computation.
  - Let `W = weight_param = 125`, `n_steps = ceil(n_frames / W)`, and `M = n_steps + 64`. Window
    index `w` runs from `-32` to `n_steps + 31` (stored at array index `i = w + 32` in `0 .. M - 1`),
    covering 32 lookbehind windows before the block and 32 lookahead windows after it.
  - **Stage 1 — Local 16th-order covariance LPC RMS + 2nd-order AR fit** (`0x10001bba0`–`0x10001bd67`
    mono, `0x10001d1f0`–`0x10001d5b6` stereo; skipped on `--bitrate` retry passes when
    `skip_analysis` at `[mono+0x42c85]` / `[stereo+0x65cb5]` is set):
    - A reverse-ordered double ring buffer (`FUN_10001f090`) is primed with 16 warmup samples before
      window `-32`.
    - For each window `w`, `W` samples are pushed and two exact covariance-method LPCs are fitted
      via `FUN_100029ab0` + `FUN_1000298d0` + `FUN_100029500` (LDLT solver, energy gate `r[0] >= 0.5`
      at `0x10003cdc8`, underflow reset `r[0] < 2^-30` at `0x10003d258`, pivot threshold `2^-17` at
      `0x10003d250`, singular fallback picking first `k` with `r[k+1] == r[0]` else `coef[0] = 1.0`):
      one of order 16 (for masking/unpredictability RMS) and one of order 2 (for `--ans`).
    - Each of the `W` samples in window `w` is predicted with the 16-tap LPC (`FUN_1000297a0`,
      rounded with `cvtsd2si`), clamped to the channel's `post=1` `[min, max]`, and the window RMS is
      `rms[w + 32] = sqrt((1 / W) * sum_t (x[s0 + t] - pred_t)^2)`.
  - **Stage 2 — Quality scaling**: `raw[i] = rms[i] / factor` for `i = 0 .. M - 1`, where
    `factor = exp2(quality * 0.5)` (`0x10001be40` mono, `0x10001d710` stereo).
  - **Stage 3 — Causal 3-point spike suppression** (`0x10001c078`–`0x10001c0d7` mono,
    `0x10001d888`–`0x10001d925` stereo): for `i = 1 .. M - 2` in place,
    `raw[i] = min(raw[i], max(raw[i - 1], raw[i + 1]))` (using the already-updated `raw[i - 1]`).
  - **Stage 4 — Top-10% cap (90th percentile)** (`0x10001c0d9`–`0x10001c253` mono,
    `0x10001d930`–`0x10001db8e` stereo): let `k = M / 10` (integer division, `0x66666667` magic
    multiply); let `cap` be the `k`-th largest element of `raw[0 .. M - 1]` (0-indexed descending);
    clamp every `raw[i] = min(raw[i], cap)`.
  - **Stage 5 — Strictly-causal / anti-causal EMA minimum** (`0x10001c253`–`0x10001c30d` mono,
    `0x10001db8e`–`0x10001dc99` stereo; constants `0.25` at `0x10003ce08`/`0x10003d220` and `0.75` at
    `0x10003d1b8`/`0x10003d230`):
    - Forward: `s = 0.0`; for `i = 0 .. M - 1`: `smooth[i] = s; s = 0.75 * s + 0.25 * raw[i];`
    - Backward: `s = 0.0`; for `i = M - 1` down to `1`:
      `smooth[i] = min(smooth[i], s); s = 0.75 * s + 0.25 * raw[i];`
  - **Stage 6 — Step extraction** (`0x10001c30d`–`0x10001c3a8` mono, `0x10001dc99`–`0x10001dd6c`
    stereo): for `j = 0 .. n_steps - 1`, `step[j] = max(1, (int)smooth[j + 32])` (`cvttsd2si`
    truncation). Also records `max_step = max(1, max step across channels)` at `[mono+0x42c80]` /
    `[stereo+0x65cb0]` (used by `--bitrate` to detect when a block is already lossless).
  - Verified against the official `ofs`: every schedule entry is the same on the synthetic files at
    qualities 0, 3 and 6, and on 30 s clips of 8 tracks at qualities 0, 1, 2.2, 4 and 8 (851720 entries).
  - The LDLT inner product has to be computed as `(A[i][k] * D[k]) * A[j][k]` (`0x100029590`). With
    another order 5 of those 851720 entries were off by one, only on 24-bit music: about 650 synthetic
    signals did not show it.
  - Note: official `ofs` crashes (`SIGSEGV`) on inputs shorter than `8250` values because
    `0x100034b2a` copies `block_values - 0x203a` for the next block's lookbehind without guarding
    against negative counts.
  - Note on 32-bit `--correction`: the range coder's minimum normalized range is `0x800001`, so
    `decode_uniform(step + 1)` (mode `0x10`) and `decode_uniform(step | 1)` (mode `0x11`) require
    `step <= 0x800000`. Official `ofs` does not cap `step`: on a loud 32-bit
    track it crashes (`SIGSEGV`) with `--correction` at qualities 0 and 3. Our encoder caps `step` at
    `0x800000` when it also writes the `.ofc`. On loud 32-bit music at low quality that makes a bigger
    `.ofs` with less noise than without `--correction` (seen up to quality 6). 8 and 16-bit audio
    can't reach the cap, 24-bit only with contrived signals.

### `--ans` noise shaping

- For each window `i = 0 .. M - 1`, the order-2 AR coefficients `(a1, a2)` from Stage 1 are stabilized
  by `FUN_10001b690(&a1, &a2, max_gain=4.0)`:
  1. If `a1 == 1.0 && a2 == 0.0` (silent/fallback window), set `a1 = 0.0`.
  2. Compute the pole moduli `r1, r2` of `z^2 - a1*z - a2 = 0`. If `max(r1, r2) >= 1.0`, scale
     `s = 0.9375 / max(r1, r2)` (`0x10003d1b0`), `a1 *= s`, `a2 *= s * s`.
  3. Compute the peak inverse-filter gain `g = max_w 1 / |1 - a1*e^{-jw} - a2*e^{-j2w}|` analytically
     via `FUN_10001b550` (minimizing `A*x^2 + B*x + C` on `x = cos(w) in [-1, 1]` with
     `A = -4*a2`, `B = -2*a1*(1 - a2)`, `C = 1 + a1^2 + 2*a2 + a2^2`; floor `2^-20` -> gain `1024`).
  4. If `g > 4.0`, binary search bandwidth expansion `gamma` in `[0.125, 1.0]` for up to 16
     iterations (`0x10001b7c0`–`0x10001b861`) and set `a1 *= gamma`, `a2 *= gamma * gamma`.
- In the sample quantization loop (`FUN_10001c410` mono, `FUN_10001de10` stereo), when `--ans` is
  enabled, `FUN_10002cb90` replaces plain `round(x / step)` with 2-tap error feedback:
  - `ans_pred = a1 * e[t-1] + a2 * e[t-2]` (`FUN_100029720`),
  - `idx = round((x - ans_pred) / step)` (`cvtsd2si`),
  - `e[t] = (double)x - (double)(idx * step)` pushed to the channel's error ring,
  - if `step == 1`, return `x` (after pushing `e[t]`),
  - clamp `idx` to `[-(1 << (data_bits - 1)), (1 << (data_bits - 1)) - 1]` (`0x10001c6c4`,
    `0x10001e218`).
- When `--correction` is also enabled, `--ans` selects `.ofc` version byte `0x11` (`0x10000a048`,
  `0x10000a468`) and encodes `corr = x - idx * step` through the exact dual of `decode_corr_predicted`
  (2-tap predictor `FUN_10002a2e0`/`FUN_100029fd0`/`FUN_10002a340` + 16-symbol adaptive quotient +
  uniform remainder mod `step | 1`).

### `--bitrate` rate control

- Parsed as `target_bps = round(kbps * 1000.0)` (`0x100033732`, `[opts + 0x88]`). Initial `factor`
  starts at the default `q = 3.0` (`2^1.5`) and carries over from block to block.
- Per-block feedback loop in `FUN_100034190` (`0x100034b91`–`0x100034f42`):
  1. Encode the block (`FUN_1000095d0`), passing `is_first_pass = (retry_count == 0)` so retries
     reuse the cached per-window RMS and AR coefficients.
  2. Measure actual block bitrate `cur_bps = (block_bytes * 8.0 / block_values) * channels * sr`.
  3. Compute the cumulative budget target for this block:
     - `target_bytes_cum = (target_bps / (8 * channels * sr)) * values_including_this_block`,
     - `budget_bytes = target_bytes_cum - bytes_written_before_block`,
     - `target_block_bps = max(1000.0, (budget_bytes / block_values) * 8.0 * channels * sr)`.
  4. If `target_block_bps > cur_bps && max_step == 1`, stop retrying (block is already lossless).
  5. Recover current `q = 2.0 * log(factor) * log2(e)` (`0x10003cdd8 = 1.4426950408889634`) and
     update `q` from the empirical quadratic bitrate curve (`0x10003d380`–`0x10003d3b0`):
     - `disc = 3.4969 * q^2 + 117.61552 * q + 988.976704 + 3.74 * (target_block_bps - cur_bps) / 1000.0`
       (note `3.4969 = 1.87^2`, `988.976704 = 31.448^2`, `117.61552 = 2 * 1.87 * 31.448`, `3.74 = 2 * 1.87`),
     - if `disc >= 0`: `q_new = (sqrt(disc) - 31.448) / 1.87`,
     - else: `q_new = q + (target_block_bps - cur_bps) / 1000.0 / 31.448`.
  6. Clamp `q_new >= 1.0`. If `q_new < 1.0` on two consecutive retries (`was_clamped_1` at
     `0xf8(%rsp)`), stop retrying. Otherwise set `factor = exp2(q_new * 0.5)`.
  7. Stop if `fabs(cur_bps) <= target_bps / 100.0` (`0x100034ea2`–`0x100034eba`; note this checks
     `cur_bps` directly rather than `cur_bps - target_block_bps` — inferred to be either a silence
     short-circuit or an unintended omission of subtraction in `ofs`, so normal non-silent blocks run
     all 6 passes) or once `retry_count >= 6` (`0x100034ebc`).
  8. Commit the final encoded `COMP` (and `CORR` if `--correction`) block and carry the updated
     `factor` into the next block.

### Schedule dumper (test-only)

`ofrenc --dump-ds <file.ofs>` parses every `pred_type == 4` `COMP` block in an `.ofs` file and
prints block size, dimensions, `post`/`pred`/`ent`, LPC order/right-order/interval/`pred_weight`,
`ent_weight`, `weight_param`, and the full per-channel step schedules.
