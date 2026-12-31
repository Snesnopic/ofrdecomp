# Status

## How things get verified

There are three levels of evidence, and they aren't interchangeable:

- **Reference**: `tests/conformance/` compares against the official binaries in both directions.
  This is the only proof of compatibility. It runs in CI, where the binaries are downloaded.
- **Golden**: output compared byte for byte with the previous reference-verified build. Proves
  that a change altered nothing, for the paths the matrix covers.
- **Local**: `ctest`, sanitizers and fuzzing. These prove self-consistency and robustness, not
  compatibility: an encoder and a decoder can agree with each other and both be wrong.

The rewrite after commit `46c3868` (the last full CI run) was checked with **Golden** (1476 encode
and decode combinations, no byte differs from `46c3868`), with **Local**, and on 2026-11-14 with
**Reference** against the official v5.100 package under Rosetta: `run.sh` in both directions,
`run_float.sh`, `run_dualstream.sh` and `sdk_diff.sh`.

The encoder was reworked on 2026-12-25, so its output is no longer the one of `46c3868`. All four
suites were run again on the result: 12341 lossless checks, 84 Float, 420 DualStream and the C API
transcript, no failure.

Real music, 54 tracks at 16 and 24 bits, 44.1 to 96 kHz, always against the official binaries:

| What | Checks | Failures |
|---|---|---|
| Lossless, both directions, 30 s native clips, 8 s clips as mono, 8 and 32-bit, 6 whole tracks (build `c55554b`) | 4134 | 0 |
| Reworked encoder, 44 tracks, presets 2, 4, 7, 10 and max, 30 s clips | 220 | 0 |
| Reworked encoder and official one, 6 whole tracks | 42 | 0 |
| Float in both directions and DualStream decoding, 12 tracks, mono and stereo, 8 s clips | 576 | 0 |
| DualStream with correction files, 8 tracks, 10 and 30 s clips, stereo, mono, 8 and 32-bit, `--ans`, one whole track | 130 | 0 |

## Coverage

| Area | Evidence |
|---|---|
| Lossless decoder, `pred` 1 and 3, `ent` 1 to 3, `post` 1 and 2, mono and stereo, 8/16/24/32-bit | Reference |
| Lossless encoder, same matrix | Reference |
| `pred_type=2`, mono and stereo, `ent` 1 and 3 | Reference, direction B. No file from the official encoder is known to use it |
| Encoder with several blocks, types varying per block | Reference, direction B, including 1.5M-frame signals |
| Encoder orders up to 128, mono and stereo | Reference, direction B |
| All eight cascade sizes, common step division (`post=1` multiplier and offset) | Reference, direction B |
| Value remap (`post=2`) writing, mono and stereo, 8/16/24/32-bit signed and unsigned | Reference, direction B (`run.sh` `remap` mode, `UINT8/16/24/32` decoded by official `ofr`) |
| C API: return values, `readHead`/`readTail`, seek, `decodeFile`, `infoFile`, tags, custom readers | Reference, `sdk_diff.sh` |
| Damaged and truncated files | Reference: `sdk_files.py` patterns, and 559 of 560 random single-bit damages (see [format.md](format.md)); fuzzed |
| Float decoder and encoder, ordinary values, zeros | Reference, both directions |
| Float subnormals, infinities, NaNs | Reference, both directions (the build at `46c3868` got subnormals wrong) |
| DualStream decoder, mono and stereo, 16/24-bit, qualities 0 to 10, modes fast/normal/high/extra/best, `--ans`, `--bitrate 400`, `--optimize best`, `--seek min` | Reference, `run_dualstream.sh` |
| DualStream correction files (`.ofc`), mono and stereo, 8/16/24/32-bit, modes `0x10` and `0x11` (`--ans --correction`), missing-`.ofc` fallback | Reference, `run_dualstream.sh` and real music; truncated/damaged/mismatched `.ofc` in `ofr_tests` |
| DualStream encoder (`.ofs` + `.ofc`), `--quality`, `--correction` (modes `0x10` and `0x11`), `--bitrate`, `--ans`, mono and stereo, 8/16/24/32-bit | Reference: `run_dualstream.sh` direction B and real music. At a fixed quality the lossy audio is the same the official encoder gives; `--bitrate` follows the same rule but not the same bytes |
| DualStream encoder, files below 8250 values, 32-bit `--correction` at low quality | Reference for decoding: `ofs` restores the original from our files. The official encoder crashes on both, so there is nothing to compare the steps with |
| Full-scale DualStream files (post-processor clamp) | Reference, `run_dualstream.sh` (the build at `46c3868` failed 22 of 84 such cases) |

The Linux reference library decodes some `pred=3` streams differently from the macOS one, so the
Linux CI job leaves cascade predictors out. See the comment in `.github/workflows/conformance.yml`.

## Encoder

Parameters go through `OFR_EncodeParams`; nothing is read from the environment by the library (the
test encoder, `tests/conformance/ofrenc.cpp`, maps `OFR_*` variables onto the struct). Long files are
split into independent blocks, which are encoded in parallel when `threads` allows it and searched
separately when `search` is on. Its presets, sizes and measurements are in [encoder.md](encoder.md).

Predictor orders stop at 128: the reference keeps its covariance matrices in 128-row arrays, so
the 192 and 256 entries of its order table can't work. That explains the desync seen long ago at
those orders.

The mono LPC prediction is an SSE dot product in the reference (pairs joined with `haddpd` into two
running sums). A plain sequential sum, used here until 2026-11, rounds differently often enough at
32 bits and orders 96 to 128 to change a prediction now and then: files from the official encoder's
`insane`/`ultra` modes decoded wrong, and the official decoder rejected some of this encoder's.

## Not implemented

- RECV (recovery) blocks: the official v5.100 tools don't implement them either. Their hidden `--repair`
  answers "not yet implemented", the hidden `--recovery` changes nothing in the files, and the tag is in none
  of the binaries. A RECV block after `TAIL` is skipped, by the official decoder and by this one.
- Files from before the 4.5 series: the official library can't open them either.
- Skipping the LPC solve during cascade segments in `pred=3`, which the reference does for speed.
