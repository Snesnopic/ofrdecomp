# Encoder

## What the official presets write

Read out of streams the official v5.100 encoder produced from music. Blocks hold 882000 values, the
LPC update interval is always 128, and presets from 1 up allow the `post=2` remap.

| Preset | `pred` | LPC order (stereo, own + other channel) | Cascade stages (own + other channel taps) | Solve interval |
|---|---|---|---|---|
| 0, 1 | 1 | 8+4 | | |
| 2 | 1 | 16+8 | | |
| 3 | 1 | 24+12 | | |
| 4 | 3 | 8+4 | 8+8, 64+24, 32+16, 16+8 | 32 |
| 5 | 3 | 8+4 | 8+8, 96+32, 48+16, 24+8 | 16 |
| 6 | 3 | 16+8 | 8+8, 128+32, 64+16, 32+8 | 8 |
| 7 | 3 | 16+8 | 8+8, 192+64, 96+32, 48+16 | 8 |
| 8 | 3 | 24+12 | 8+8, 256+64, 128+32, 64+16 | 4 |
| 9 | 3 | 32+16 | 16+8, 512+128, 256+64, 128+32, 64+16 | 4 |
| 10, max | 3 | 44+20 | 16+8, 896+128, 256+64, 128+32, 64+16 | 4 |

Mono uses the total LPC order (12, 24, 36, 48, 64) and the first number of each stage. The cascade
decay is 992/1024 and the combiner window 256. The step is 1/1000 for the first stage, fitted for
the longest one and 100/1000 for the others. From preset 2 the LPC window, that step and the entropy
window are fitted to the signal. The entropy coder is `ent` 1 or 2, and `ent=3` with max.

## What this encoder does

`OFR_EncodeParams` holds every choice; `ofr_preset_params` (`EncodeOptions::preset` in the C++ API)
fills it for a preset.

- Presets 0 to 10 use the predictors above.
- `tune` (preset 2 and up) fits, per block, the LPC window and the cascade steps on an excerpt of
  131072 frames, then `ent` 1 or 2 and its window on the real residuals.
- `search` (preset max) also considers `ent=3`, compares with a short plain LPC, and uses a cascade
  larger than any official one: 16+8, two of 896+128 with a slow and a fast step, 256+64, 128+32,
  64+16, 32+8, 16+8, combiner window 512.
- Both predictors of `pred=3` learn from every sample whichever is in use, so each runs once and the
  better one of every segment, by squared error, is picked afterwards.
- When a channel only uses multiples of a step, such as 16-bit audio in 24-bit samples, `post=1`
  divides it out.
- `remap` (preset 1 and up) looks for the gaps left by a digital volume change and packs the values
  with `post=2`, at every bit depth (the official encoder stops at 16 bits). The remapped block is
  kept only when it is smaller. See [post2_remap_analysis.md](post2_remap_analysis.md).

## Sizes

Against the official encoder at the same preset, negative is smaller. The settings were chosen on 10
other clips, which are left out here.

| Preset | 44 tracks, 30 s clips, total | Mean per track | Range | Smaller on |
|---|---|---|---|---|
| 2 | -0.025% | -0.019% | -0.51% to +0.34% | 27 of 44 |
| 4 | -0.122% | -0.128% | -1.34% to +0.04% | 36 of 44 |
| 7 | -0.142% | -0.165% | -1.70% to +0.04% | 38 of 44 |
| 10 | -0.140% | -0.168% | -1.86% to +0.07% | 38 of 44 |
| max | -0.239% | -0.300% | -1.70% to -0.00% | 44 of 44 |

On 6 whole tracks max is 0.248% smaller and preset 7 0.101% smaller. Blocks of 441000 frames instead
of 1048576 give 0.225%, blocks of 4194304 the same 0.248%.

Value remap, on 20 s clips of 8 tracks whose volume was changed digitally:

| Signal | Preset | Against no remap | Against the official encoder |
|---|---|---|---|
| 16-bit, gain 1.06 to 1.8 | 2 | -5.97% | +0.01% |
| 16-bit, gain 1.06 to 1.8 | max | -6.17% | -0.22% |
| 16-bit audio in 24 bits, gain 0.7 and 0.89 | 2 | -46.96% | -46.99% |
| 16-bit audio in 24 bits, gain 0.7 and 0.89 | max | -47.71% | -47.78% |

The unmodified clips have no gaps and give the same bytes with and without it.

## Speed

CPU seconds on an Apple M2 Pro, one thread, 30 seconds of 16-bit stereo music, best of 3. The official
tool is x86-64 and runs under Rosetta there, so this compares what one gets on that machine, not the code.

| Preset | Decode, `00dcb7c` | Decode, now | Decode, official | Encode, `00dcb7c` | Encode, now | Encode, official |
|---|---|---|---|---|---|---|
| 0 | 0.13 | 0.13 | 0.14 | 0.11 | 0.09 | 0.14 |
| 2 | 0.18 | 0.16 | 0.20 | 0.97 | 0.35 | 0.26 |
| 5 | 0.38 | 0.37 | 0.41 | 1.33 | 0.77 | 0.55 |
| 7 | 0.57 | 0.45 | 0.58 | 1.72 | 1.01 | 0.83 |
| 10 | 1.92 | 0.87 | 1.54 | 4.48 | 2.28 | 2.79 |
| max | 1.94 | 0.87 | 1.56 | 8.31 | 4.70 | 9.62 |

What makes the difference, without touching a single result:

- the LDLT solve works by columns, so that the same subtractions in the same order can run on vectors;
- each cascade filter is a fixed chain of float additions, but the filters of different stages and
  channels are independent: three of them advance together, and the weight update rides along;
- when decoding, the LPC weights are not solved for a segment that uses the cascade, as in the reference;
- the `ent=1` and `ent=2` frequencies are kept cumulative and searched with vectors instead of a tree;
- the entropy settings are compared by counting bytes, which needs neither cumulative frequencies nor output.

To repeat the sizes on other music: `tests/conformance/run_corpus.py`.
