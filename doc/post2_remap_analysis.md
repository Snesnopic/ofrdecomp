# post_type=2 value-remap table (tonal/synthetic signals only)

Active only when a channel's transform flag (obj+0x9a global, obj+0x98+ch per-channel) == 1.
Triggered by signals with few distinct values relative to their range (pure sine, ramp). NEVER by
real audio (so the 24/24 standard-preset matrix already passes on realistic sources).

## Functions (all decompiled)
- init `FUN_00017c40` (post=2 vtable[0]): per channel reads A (signext 16b → obj+0x24+ch*4),
  B (signext 16b → obj+0x1c+ch*4), then a half-split flag bit (→ obj+0x98+ch; sets obj+0x9a if any set).
  If flag==0: copy A→obj+0xc+ch*4, B→obj+0x14+ch*4 (identity min/max). [THIS is what we already do.]
  If flag==1: read 4-bit idx (range>>4, cap 0xf); read more via FUN_00016bf0 ×2 + ldexp DAT_196e8(2^52)
  to form a double scale; transform index uVar10 = idx; call `FUN_00017f00(scale, obj, ch, uVar10,
  obj+0x38+ch*0x18, rc)` to build the present-value bitmap. After the per-channel loop, if obj+0x9a:
  call `FUN_000189f0(obj, ch, flag[ch])` per channel to build the inverse map (obj+0x68) + final min/max.
- bitmap builder `FUN_00017f00(scale, obj, ch, transform_idx, mapstruct=obj+0x38+ch*0x18, rc)`:
  A=obj+0x24, B=obj+0x1c. alloc candidate bitmap [A..B] (FUN_00019030). For v in [A..B]:
  cand = transform[transform_idx](scale, v); if A<=cand<=B mark candbitmap[cand]=1.
  Then 4 adaptive ctxs: c0=FUN_00002bd0(2,0x8000), c1(2), c2(2), c3(3,0x8000).
  For v in [A..B]: prevPresent = map[v-1] (0 if oob); nextCand = candbitmap[v+1].
  if candbitmap[v]==1: map[v]=1.
  else: decode bit b from c0 → map[v]=b. if (map[v]!=0 && (nextCand||prevPresent)):
    - prev==0 && nextCand==1: decode from c1; if symbol hits top, clear map[v+1] (and skip it).
    - prev==1 && nextCand==0: decode from c2; if top, clear map[v-1].
    - prev==1 && nextCand==1: decode ternary from c3; cases clear map[v+1] or map[v-1].
  (This refines which candidates are actually present using run/neighbor context.)
- inverse builder `FUN_000189f0(obj, ch, transform_flag)`: alloc inverse table obj+0x68 over [A..B]
  (FUN_00018e70). fill out-of-[min,max] with 0xfffffff. If flag==0: identity table[v]=v, min/max=A/B.
  If flag==1: walk map bitmap (obj+0x38); table[0]=0; for i in 1..B if map[i]==1: table[count++]=i
  (positive side); for i=-1..A if map[i]==1: table[-count2--]=i (negative side). Sets obj+0x14=count-1
  (max index), obj+0xc=min index. → dense index → sparse original value.
- apply `FUN_00018cb0(obj, dest, count)`: if obj+0x9a && count: for each sample/ch:
  dest[i] = table[ch][ dest[i] ]; throw if == 0xfffffff. (table at *(obj+0x68+ch*0x18))

## transforms (DAT_21bd0[idx], double scale, int v) → int candidate
- 0,6 (FUN_00017b70): floor(v*scale)
- 1 (FUN_00017b90): ceil(v*scale)
- 2 (FUN_00017bb0): v<0 ? ceil(v*scale) : floor(v*scale)   (toward zero)
- 3 (FUN_00017be0): v<0 ? floor(v*scale) : ceil(v*scale)    (away from zero)
- 4 (FUN_00017c10): floor(v*scale + 0.5)                     (DAT_19770 = 0.5)
- 5 (FUN_00017c30): lrint(v*scale)                           (round to nearest even)

## Helpers
FUN_00019030(struct, lo, hi): alloc int[] indexed [lo..hi], struct[0]=base-lo (so [v] valid),
struct[2]=lo, struct+0x14=hi, struct[1]=refcount. FUN_00018e70 = same for the inverse (int table).
FUN_00016bf0 = read bits helper (range-coded). DAT_196e8 = 2^52 via ldexp? (scale formed as
(long)(hi<<32|lo) / 2^52). transform_idx (uVar10) is the 4-bit idx read before the scale.

## Implementation notes
- Reuses FastCtx-style adaptive trees (FUN_00002bd0/df0) already ported.
- The decoder implements `flag==1` in `src/core/optimfrog_decoder_post2.cpp`.

## Official encoder (`ofr` v5.100, macOS x86_64, image base `0x100000000`)

Analyzed via disassembly and constant-pool inspection of `ofr` v5.100.

### Preset & block-level dispatch
- Preset setup (`0x100033379`–`0x1000333a4`): sets configured `post_type` (field `0x5c` -> encoder `0x13c`) to `2` for presets `> 0` and `1` for preset `0` (`fastnew` / `0`).
- Per-block dispatch (`0x100009d29`–`0x100009f15`): when configured `post_type == 2`, checks `bitspersample < 17` (`cmpl $0x11, 0x1c4(%r14)` at `0x100009d3e`). For `> 16`-bit audio, `ofr` falls back to `post_type = 1`.
- For `<= 16`-bit audio with `post_type == 2`, `ofr` always emits a `post=2` block header without re-encoding a `post=1` comparison block: per-channel `flag=0` writes only `A`, `B`, and a 1-bit `0`.
- When `post=2` runs: `0x100006c70` sets bit depth/channels, `0x100005180` (vtable[1]) analyzes and remaps samples in-place, `0x1000035f0` (vtable[0]) writes the `post=2` header into the range encoder, and `0x100006c90` computes `data_bits` from the remapped per-channel min/max.

### Analysis, transform/scale search, and acceptance (`0x100005180`)
1. **Range, presence, histogram (`0x100005df0`)**: scans the block to compute per-channel `[A, B]`, boolean presence bitmap `actual[A..B]`, and sample-count histogram `hist[A..B]`.
2. **Effective density ratio (`0x1000061c0`, inlined at `0x1000051f5` and `0x100004dd3`)**:
   - Let `lim = min(-A, B)`. If `lim <= 0`, returns `1.0`.
   - Walks symmetrically outward `k = 1..lim`, accumulating `mass += hist[k] + hist[-k]` and `cnt += present[k] + present[-k]` until `mass >= (int)((frames - hist[0]) * 0.5)`.
   - Computes `ratio = 2.0 * k_reached / cnt` (clamped to `1.0` if `cnt == 0` or `ratio < 1.002`).
   - Channels with initial `ratio < 1.002` skip search immediately (`scale = 1.0`, `flag = 0`).
3. **Denoised presence bitmap (`0x100006280`)**:
   - For each `v` in `[A..B]`, takes `ref = min_nonzero(hist[v-1], hist[v+1])`.
   - If `ref >= 40`, keeps `filtered[v] = (hist[v] >= (uint)(0.25 * ref))`; otherwise `filtered[v] = (hist[v] != 0)`.
   - Strips rare isolated off-grid outliers so interval intersection stays tight.
4. **Scale interval estimator (`0x100006370`)**:
   - Requires `A <= 0 <= B` and `bitmap[0] == 1`. Starts with `[lo, hi] = [1.0, 256.0]`, source index `k = 0`.
   - Walks positive `b = 1..B` where `bitmap[b] == 1`, using per-transform offset tables at `0x10003d730` (`off_hi`) and `0x10003d770` (`off_lo`) for `tidx = 0..6`:
     - `0` (`floor`), `2` (toward zero): `(0.0, -0.9999999999)`
     - `1` (`ceil`), `3` (away from zero): `(0.9999999999, 0.0)`
     - `4` (`floor(v*s + 0.5)`), `5` (`lrint(v*s)`): `(0.5, -0.5)`
     - `6` (biased `floor`, later mapped to `0`): `(0.015625, -1.015625)`
   - Intersects `[lo, hi]` with `[(b - off_hi) / k, (b - off_lo) / k]`. If empty, checks whether `ceil((b - off_hi) / hi) == floor((b - off_lo) / lo)` yields a unique jumped index `k_new > last_good_k` whose intersection is non-empty; if so, advances `k = k_new`, else counts a mismatch and leaves `[lo, hi]` unchanged.
   - Search tries all `tidx = 0..6` on both raw `actual` and denoised `filtered` bitmaps.
5. **Candidate scale evaluation (`0x1000065e0`)**:
   - Skips if `(lo == 1.0 && hi == 1.0)` or `hi < 1.002`.
   - With `mid = 0.5 * (lo + hi)`, tests `{lo, lo + 1e-10, mid, hi - 1e-10, hi}`, plus `floor(mid + 0.5)` when `|mid - floor(mid + 0.5)| < 0.001` (exact integer scales).
   - Evaluates each candidate `>= 1.002` with dry-run `0x100003a70(..., rc = NULL)` and picks the highest estimated byte savings.
6. **Cross-channel test (`0x1000056e0`–`0x10000595b`)**:
   - For stereo, also tests each other channel's best `(tidx, scale)` on this channel via dry-run `0x100003a70`.
7. **Dry-run cost & presence-map encoder (`0x100003a70`)**:
   - Dual-purpose: writes to range coder when `rc != NULL`, or tracks adaptive log-probabilities (`0x10002f8f0` returns `header_bytes`) when `rc == NULL`.
   - Builds `cand[A..B]` by marking `cand[xform(tidx, scale, v)] = 1` for `v` in `[A..B]`.
   - Walks `v = A..B` emitting the exact dual of decoder `build_present`:
     - If `cand[v] == 1`: sets `out_present[v] = 1` (no symbol emitted).
     - Else if `actual[v] == 0`: emits `c0: 0`.
     - Else (`actual[v] == 1`): emits `c0: 1`, sets `out_present[v] = 1`, and when `prevP || nextC`:
       - `prevP == 0 && nextC == 1`: emits `c1: 0` if `actual[v+1] == 0` (clears `out_present[v+1]` and skips `v+1`), else `c1: 1`.
       - `prevP == 1 && nextC == 0`: emits `c2: 0` if `actual[v-1] == 0` (clears `out_present[v-1]`), else `c2: 1`.
       - `prevP == 1 && nextC == 1`: emits `c3: 0` if `actual[v-1] == 0` (clears `out_present[v-1]`), else `c3: 1` if `actual[v+1] == 0` (clears `out_present[v+1]` and skips `v+1`), else `c3: 2`.
   - Verifies every `actual[v] == 1` has `out_present[v] == 1` (`0x100004d80`–`0x100004d9e`).
   - In dry-run, computes post-encoding density `r_eff` on `out_present` (`0x100004dd3`–`0x100004e93`) and estimated net byte savings (`0x100004e99`–`0x100004ed8`):
     `savings = frames * log2(r_eff) / 8.0 - header_bytes`.
8. **Final acceptance gate (`0x1000059e3`–`0x100005a95`)**:
   - Rejects (resets channel to `scale = 1.0`, `flag = 0`) if:
     - `r_raw == 1.0`, or
     - `savings < 441.0` bytes, or
     - `capture = (r_eff - 1.0) / (r_raw - 1.0) < 0.05`, or
     - `capture < 0.5` and `savings < 1764.0` bytes.
   - Note (*inferred* rationale): `441` and `1764` bytes correspond to 0.01 s and 0.04 s of 44.1 kHz 8-bit/16-bit audio, preventing marginal remaps on short or noisy blocks from risking predictor degradation.
9. **Forward lookup & header serialization (`0x100006950`, `0x1000035f0`)**:
   - `0x100006950` maps `0 -> 0`, positive `out_present` values to `1..out_max`, negative `out_present` values to `-1..out_min` (identity if `scale == 1.0`), and `0x100005b32` applies the table in-place.
   - `0x1000035f0` writes per channel: `A` (`encode_split(bps)`), `B` (`encode_split(bps)`), 1-bit `flag = (scale != 1.0)`. When `flag == 1`, writes `tidx` (`encode_uniform(16)`), `qscale = (int64_t)(scale * 2^52)` (asserting `scale * 2^52 == floor(scale * 2^52)`, which holds for any IEEE 754 double `scale >= 1.0` fitting in `int64_t`) as two little-endian 32-bit values (`4 × encode_uniform(256)` each), then invokes `0x100003a70(..., rc)`.

### Differences in `ofrdecomp`'s encoder
- On ranges wider than 131072 values the official walk is replaced by a search on up to 16384 samples: residues modulo small numbers for rational gains, the spectrum of the differences for the others.
- A step also fits all its submultiples, and the search may land on one of those (11.2 instead of 179.2). `refine_multiple` climbs to the largest multiple that still fits 95% of the values.
- Works across all integer sample depths (`8/16/24/32-bit`, signed and unsigned), bounded by memory/time limits and the decoder's `B - A < 2^28` span cap across all channels of the block.
- Instead of heuristic byte-savings thresholds (`441` / `1764` bytes), builds the candidate `post=2` block and keeps it only when its actual encoded byte size (header + payload) is strictly smaller than the `post=1` block; otherwise emits the unchanged `post=1` block byte-identically.
