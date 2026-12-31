#!/usr/bin/env bash
# end-to-end check of the ofr tool: a WAV file has to come back byte for byte.
set -eu

OFR="$1"
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

python3 - "$WORK" <<'PY'
import math, struct, sys
work = sys.argv[1]
def wav(path, channels, bits, fmt=1, frames=30000, extra=b'LIST\x04\x00\x00\x00test'):
    data = bytearray()
    for i in range(frames):
        for c in range(channels):
            v = 0.5 * math.sin(i * 0.02 + c)
            if fmt == 3: data += struct.pack('<f', v)
            elif bits == 8: data.append(int(128 + v * 100))
            else: data += int(v * (1 << (bits - 2))).to_bytes(bits // 8, 'little', signed=True)
    align = channels * bits // 8
    head = b'fmt ' + struct.pack('<IHHIIHH', 16, fmt, channels, 44100, 44100 * align, align, bits)
    body = b'WAVE' + head + b'data' + struct.pack('<I', len(data)) + bytes(data) + extra
    open(path, 'wb').write(b'RIFF' + struct.pack('<I', len(body)) + body)
wav(work + '/s16.wav', 2, 16)
wav(work + '/m8.wav', 1, 8)
wav(work + '/s24.wav', 2, 24)
wav(work + '/f32.wav', 2, 32, fmt=3)
PY

for name in s16 m8 s24 f32; do
  for preset in 0 2 5; do
    "$OFR" --encode --silent --overwrite --md5 --preset "$preset" "$WORK/$name.wav" --output "$WORK/$name.ofr"
    "$OFR" --decode --silent --overwrite "$WORK/$name.ofr" --output "$WORK/$name.out.wav"
    cmp "$WORK/$name.wav" "$WORK/$name.out.wav"
    "$OFR" --verify "$WORK/$name.ofr"
    "$OFR" --check "$WORK/$name.ofr"
  done
done

# DualStream CLI: --quality, --ans, --bitrate with --correction must round-trip WAV byte for byte
for name in s16 m8 s24; do
  for extra in "--quality 3" "--ans --quality 3" "--bitrate 350"; do
    # shellcheck disable=SC2086
    "$OFR" --encode --silent --overwrite --correction $extra "$WORK/$name.wav" --output "$WORK/$name.ofs"
    "$OFR" --decode --silent --overwrite --correction "$WORK/$name.ofs" --output "$WORK/$name.ds.wav"
    cmp "$WORK/$name.wav" "$WORK/$name.ds.wav"
    "$OFR" --verify "$WORK/$name.ofs"
  done
done

# a lossy file only when it was asked for, with a valid number
for bad in "--mode high" "--ans" "--correction" "--preset 5 --mode fast" "--quality abc" "--quality -1" "--quality 101" \
           "--quality 3x" "--bitrate 0" "--bitrate abc" "--quality 3 --mode bogus"; do
  # shellcheck disable=SC2086
  if "$OFR" --encode --silent $bad "$WORK/s16.wav" --output "$WORK/bad.ofs" 2>/dev/null; then echo "accepted: $bad"; exit 1; fi
  [ ! -e "$WORK/bad.ofs" ]
done
if "$OFR" --encode --silent --quality 3 --correction "$WORK/s16.wav" --output "$WORK/same.ofc" 2>/dev/null; then echo "overwrote the .ofs"; exit 1; fi

# a raw stream has no stored container, so asking for WAV gets a fresh header
head -c 40000 /dev/urandom > "$WORK/noise.raw"
"$OFR" --encode --silent --raw --channelconfig STEREO_LR --sampletype SINT16 --rate 44100 "$WORK/noise.raw" --output "$WORK/noise.ofr"
"$OFR" --decode --silent --raw "$WORK/noise.ofr" --output "$WORK/noise.out.raw"
cmp "$WORK/noise.raw" "$WORK/noise.out.raw"
"$OFR" --decode --silent "$WORK/noise.ofr" --output "$WORK/noise.wav"
[ "$(wc -c < "$WORK/noise.wav")" -eq 40044 ]

# a file with whole blocks missing is not valid, even if every block left is intact
python3 - "$WORK" <<'PY'
import struct, sys
work = sys.argv[1]
def blocks(d):
    p, out = 0, []
    while p + 8 <= len(d):
        n = 8 + struct.unpack_from('<I', d, p + 4)[0]
        out.append(d[p:p + n])
        p += n
    return out
for name in ('s16.ofr', 'f32.ofr', 's24.ofs'):
    b = blocks(open(f'{work}/{name}', 'rb').read())
    comp = next(i for i, x in enumerate(b) if x[:4] == b'COMP')
    tail = next(i for i, x in enumerate(b) if x[:4] == b'TAIL')
    cases = {'header': b[:2], 'nocomp': b[:comp] + b[tail:], 'notail': b[:tail], 'twice': b[:tail] + b[comp:],
             'zeros': b[:tail] + [bytes(100)]}
    for case, parts in cases.items():
        open(f'{work}/cut_{case}_{name}', 'wb').write(b''.join(parts))
    open(f'{work}/recv_{name}', 'wb').write(b''.join(b[:tail + 1]) + b'RECV' + struct.pack('<I', 5) + b'12345' + b''.join(b[tail + 1:]))
PY
for cut in "$WORK"/cut_*; do
  if "$OFR" --verify "$cut" 2>/dev/null; then echo "--verify missed $(basename "$cut")"; exit 1; fi
done
for recv in "$WORK"/recv_*; do "$OFR" --verify "$recv"; done

# a damaged file has to fail loudly
python3 - "$WORK/s16.ofr" <<'PY'
import sys
p = sys.argv[1]
d = bytearray(open(p, 'rb').read())
d[len(d) // 2] ^= 0x40
open(p, 'wb').write(d)
PY
if "$OFR" --verify "$WORK/s16.ofr" 2>/dev/null; then echo "--verify missed the damage"; exit 1; fi
if "$OFR" --decode --silent --overwrite "$WORK/s16.ofr" --output "$WORK/x.wav" 2>/dev/null; then echo "--decode missed the damage"; exit 1; fi
echo ok
