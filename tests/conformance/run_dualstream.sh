#!/usr/bin/env bash
# DualStream (.ofs + .ofc) decoder conformance:
#   - for every WAV, mode and quality: encode with --correction, verify plain lossy decode matches
#     ofs, and --decode --correction matches both the original WAV and ofs --decode --correction.
#   - for every WAV: verify additional variants (--ans with and without --correction, --bitrate 400,
#     --mode high, --mode extra, --optimize best, --seek min) and missing-.ofc fallback.
#   OFS: the official ofs tool; OFR_DECODER: this project's ofr
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OFS="${OFS:-$HOME/Downloads/OptimFROG_OSX_x64_5100/ofs}"
OFR_DECODER="${OFR_DECODER:-$ROOT/build/ofr}"
WORK="${WORK:-/tmp/conformance_dualstream}"
QUALITIES="${QUALITIES:-0 1 3 6 10}"
MODES="${MODES:-normal fast best}"

if [ ! -x "$OFS" ]; then
  echo "ofs not found at $OFS -- skipping DualStream conformance (set OFS=/path/to/ofs to enable)"
  exit 0
fi

rm -rf "$WORK"; mkdir -p "$WORK/tmp"
pass=0; fail=0; faillog="$WORK/failures.txt"; : > "$faillog"
note() { echo "FAIL: $*" >> "$faillog"; fail=$((fail+1)); }

# the official tools sometimes crash on exit under Rosetta: retry until one run ends cleanly
rtry_out() {
  local out="$1"; shift; local i
  for i in 1 2 3; do
    rm -f "$out"
    "$@" >/dev/null 2>&1 && [ -s "$out" ] && return 0
  done
  [ -s "$out" ]
}
rtry_pair() {
  local out1="$1" out2="$2"; shift 2; local i
  for i in 1 2 3; do
    rm -f "$out1" "$out2"
    "$@" >/dev/null 2>&1 && [ -s "$out1" ] && [ -s "$out2" ] && return 0
  done
  [ -s "$out1" ] && [ -s "$out2" ]
}
data_chunk() {
  python3 -c '
import struct, sys
d = open(sys.argv[1], "rb").read()
p = 12
while p + 8 <= len(d):
    tag, size = d[p:p + 4], struct.unpack_from("<I", d, p + 4)[0]
    if tag == b"data":
        sys.stdout.buffer.write(d[p + 8:p + 8 + size]); break
    p += 8 + size + (size & 1)
' "$1"
}

check_lossy() {
  local tag="$1" ofs_file="$2"
  local ref="$WORK/tmp/ref.wav" ours="$WORK/tmp/ours.wav"
  rtry_out "$ref" "$OFS" --decode --silent --overwrite --writefreshheader "$ofs_file" --output "$ref" || { note "$tag (no ofs decode)"; return; }
  rm -f "$ours"
  "$OFR_DECODER" --decode --silent --overwrite "$ofs_file" --output "$ours" >/dev/null 2>&1
  if [ ! -s "$ours" ]; then note "$tag (no output from our decoder)"; return; fi
  if cmp -s <(data_chunk "$ref") <(data_chunk "$ours"); then pass=$((pass+1)); else note "$tag (lossy audio differs)"; fi
}

check_correction() {
  local tag="$1" wav="$2" ofs_file="$3"
  local ref="$WORK/tmp/ref_corr.wav" ours="$WORK/tmp/ours_corr.wav"
  rtry_out "$ref" "$OFS" --decode --silent --overwrite --correction --writefreshheader "$ofs_file" --output "$ref" || { note "$tag (no ofs corr decode)"; return; }
  rm -f "$ours"
  "$OFR_DECODER" --decode --silent --overwrite --correction "$ofs_file" --output "$ours" >/dev/null 2>&1
  if [ ! -s "$ours" ]; then note "$tag (no corr output from our decoder)"; return; fi
  if cmp -s <(data_chunk "$wav") <(data_chunk "$ours") && cmp -s <(data_chunk "$ref") <(data_chunk "$ours"); then
    pass=$((pass+1))
  else
    note "$tag (corrected audio differs)"
  fi
}

python3 "$ROOT/tests/conformance/gen_dualstream.py" "$WORK/wav"

for wav in "$WORK"/wav/*.wav; do
  base=$(basename "$wav" .wav)
  ofs_file="$WORK/tmp/x.ofs"
  ofc_file="$WORK/tmp/x.ofc"

  for mode in $MODES; do
    for q in $QUALITIES; do
      tag="$base m=$mode q=$q"
      if ! rtry_pair "$ofs_file" "$ofc_file" "$OFS" --encode --silent --overwrite --correction --mode "$mode" --quality "$q" "$wav" --output "$ofs_file"; then
        note "$tag (no ofs/ofc output)"; continue
      fi
      check_lossy "$tag" "$ofs_file"
      check_correction "$tag corr" "$wav" "$ofs_file"
    done
  done

  # --ans with --correction (tests both plain lossy decode and mode 0x11 correction decode)
  tag="$base --ans"
  if rtry_pair "$ofs_file" "$ofc_file" "$OFS" --encode --silent --overwrite --ans --correction --quality 3 "$wav" --output "$ofs_file"; then
    check_lossy "$tag" "$ofs_file"
    check_correction "$tag corr" "$wav" "$ofs_file"
  else
    note "$tag (no ofs/ofc output)"
  fi

  # additional encoder variants (plain lossy decode)
  for spec in "bitrate400:--bitrate 400" "mode_high:--mode high" "mode_extra:--mode extra" "opt_best:--optimize best" "seek_min:--seek min"; do
    vname="${spec%%:*}"
    vflags="${spec#*:}"
    tag="$base $vname"
    # shellcheck disable=SC2086
    if rtry_out "$ofs_file" "$OFS" --encode --silent --overwrite $vflags "$wav" --output "$ofs_file"; then
      check_lossy "$tag" "$ofs_file"
    else
      note "$tag (no ofs output)"
    fi
  done
done

# missing .ofc: --decode --correction must warn, fall back to lossy, and match ofs
wav_one="$(ls "$WORK"/wav/*.wav | head -1)"
ofs_file="$WORK/tmp/missing.ofs"
rm -f "$WORK/tmp/missing.ofc"
if rtry_out "$ofs_file" "$OFS" --encode --silent --overwrite --quality 3 "$wav_one" --output "$ofs_file"; then
  ref="$WORK/tmp/ref_miss.wav" ours="$WORK/tmp/ours_miss.wav"
  rtry_out "$ref" "$OFS" --decode --silent --overwrite --correction --writefreshheader "$ofs_file" --output "$ref" || note "missing_ofc (no ofs decode)"
  rm -f "$ours"
  if "$OFR_DECODER" --decode --silent --overwrite --correction "$ofs_file" --output "$ours" 2>"$WORK/tmp/miss.err" &&
     [ -s "$ours" ] && grep -q "Warning: could not open correction file" "$WORK/tmp/miss.err" &&
     cmp -s <(data_chunk "$ref") <(data_chunk "$ours"); then
    pass=$((pass+1))
  else
    note "missing_ofc (fallback mismatch)"
  fi
else
  note "missing_ofc (no ofs output)"
fi

echo "=== RESULTS ==="
echo "PASS=$pass FAIL=$fail"
if [ "$fail" -gt 0 ]; then echo "--- failures (first 30) ---"; head -30 "$faillog"; fi
[ "$fail" -eq 0 ]
