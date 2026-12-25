#!/usr/bin/env python3
# conformance and size comparison on real music, at each file's native format.
#   A) the official ofr encodes a WAV, our decoder must give the same WAV back
#   B) our encoder encodes it, the official decoder must give the same WAV back
# every result is appended to a JSON lines file, so an interrupted run resumes where it stopped.
import argparse, concurrent.futures, filecmp, json, os, shutil, subprocess, sys, threading

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

ap = argparse.ArgumentParser()
ap.add_argument('corpus', help='directory of audio files, or a single file')
ap.add_argument('--work', default='/tmp/ofr_corpus')
ap.add_argument('--results', help='JSON lines output, default WORK/results.jsonl')
ap.add_argument('--clip', type=float, default=30, help='seconds taken from the middle, 0 for the whole file')
ap.add_argument('--derive', default='', help='extra variants of each file: mono, s8, s24, s32')
ap.add_argument('--ref', default='0,2,4,7,10,max', help='official presets, or mode:NAME; empty to skip')
ap.add_argument('--ours', default='0,2,4,10,max', help='our presets, or env:K=V+K=V for ofrenc; empty to skip')
ap.add_argument('--no-verify', action='store_true', help='sizes only')
ap.add_argument('--limit', type=int, default=0)
ap.add_argument('--jobs', type=int, default=2)
ap.add_argument('--ofr-ref', default=os.path.expanduser('~/Downloads/OptimFROG_OSX_x64_5100/ofr'))
ap.add_argument('--build', default=os.path.join(ROOT, 'build'))
args = ap.parse_args()

OURS = os.path.join(args.build, 'ofr')
OFRENC = os.path.join(args.build, 'ofrenc')
RESULTS = args.results or os.path.join(args.work, 'results.jsonl')
CODEC = {'s8': 'pcm_u8', 's16': 'pcm_s16le', 's24': 'pcm_s24le', 's32': 'pcm_s32le'}
lock = threading.Lock()


def run(cmd, out, env=None, tries=1):
    # the official tools sometimes crash under Rosetta: retry only when there is no output at all
    for _ in range(tries):
        if os.path.exists(out):
            os.remove(out)
        r = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
        if os.path.exists(out) and os.path.getsize(out) > 0:
            return r.returncode
    return None


def probe(path):
    r = subprocess.run(['ffprobe', '-v', 'error', '-select_streams', 'a:0', '-show_entries',
                        'stream=sample_fmt,bits_per_raw_sample,channels,sample_rate:format=duration',
                        '-of', 'json', path], capture_output=True, text=True)
    j = json.loads(r.stdout)
    s = j['streams'][0]
    bits = int(s.get('bits_per_raw_sample') or 0) or {'u8': 8, 's16': 16, 's32': 32}.get(s['sample_fmt'].rstrip('p'), 0)
    return bits, s['channels'], int(s['sample_rate']), float(j['format']['duration'])


def make_wav(src, variant, info, dst):
    bits, channels, _, duration = info
    cmd = ['ffmpeg', '-v', 'error', '-y']
    if args.clip and duration > args.clip:
        cmd += ['-ss', f'{(duration - args.clip) / 2:.3f}', '-t', str(args.clip)]
    cmd += ['-i', src, '-map', '0:a:0', '-map_metadata', '-1', '-fflags', '+bitexact']
    fmt = f's{bits}'
    filters = []
    if variant == 'mono' and channels == 2:
        filters.append('pan=mono|c0=c0')
    elif variant == 's32':
        # a non-trivial gain, or the low bits would all be zero
        fmt = 's32'
        filters.append('volume=0.7071:precision=double')
    elif variant.startswith('s'):
        fmt = variant
    if filters:
        cmd += ['-af', ','.join(filters)]
    subprocess.run(cmd + ['-c:a', CODEC[fmt], dst], check=True)
    return int(fmt[1:]), 1 if variant == 'mono' else channels


def wav_to_raw(wav, raw):
    d = open(wav, 'rb').read()
    p = 12
    while d[p:p + 4] != b'data':
        p += 8 + int.from_bytes(d[p + 4:p + 8], 'little')
    n = int.from_bytes(d[p + 4:p + 8], 'little')
    with open(raw, 'wb') as f:
        f.write(d[p + 8:p + 8 + n])
    return n


def job(item, done):
    name, src, variant = item
    tag = f'{name}:{variant}:{args.clip:g}'
    todo = [('ref', p) for p in args.ref.split(',') if p] + [('ours', p) for p in args.ours.split(',') if p]
    todo = [t for t in todo if (tag, *t) not in done]
    if not todo:
        return 0
    d = os.path.join(args.work, 'tmp', f'{name}_{variant}')
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    bad = 0
    try:
        info = probe(src)
        wav, raw = os.path.join(d, 'in.wav'), os.path.join(d, 'in.raw')
        bits, channels = make_wav(src, variant, info, wav)
        pcm = wav_to_raw(wav, raw)
        for side, p in todo:
            ofr, back = os.path.join(d, 'x.ofr'), os.path.join(d, 'back.wav')
            original, extra = wav, []
            if side == 'ref':
                level = ['--mode', p[5:]] if p.startswith('mode:') else ['--preset', p]
                code = run([args.ofr_ref, '--encode', '--silent', '--overwrite', *level, wav, '--output', ofr], ofr, tries=3)
                decoder = OURS
            elif p.startswith('env:'):
                env = dict(os.environ, **dict(kv.split('=') for kv in p[4:].split('+')))
                code = run([OFRENC, raw, ofr, str(info[2]), str(channels), str(bits)], ofr, env)
                decoder, original, extra = args.ofr_ref, raw, ['--raw']
            else:
                code = run([OURS, '--encode', '--silent', '--overwrite', '--preset', p, wav, '--output', ofr], ofr)
                decoder = args.ofr_ref
            size, status = 0, 'ok'
            if code is None:
                status = 'no encode'
            else:
                size = os.path.getsize(ofr)
                if not args.no_verify:
                    code = run([decoder, '--decode', '--silent', '--overwrite', *extra, ofr, '--output', back], back,
                               tries=3 if side == 'ours' else 1)
                    if code is None:
                        status = 'no decode'
                    elif not filecmp.cmp(original, back, shallow=False):
                        status = 'differs'
                    elif side == 'ref' and code != 0:
                        status = 'decoder reported damage'
            if status != 'ok':
                bad += 1
                os.makedirs(os.path.join(args.work, 'bad'), exist_ok=True)
                if size:
                    shutil.copy(ofr, os.path.join(args.work, 'bad', f'{name}_{variant}_{side}_{p}.ofr'.replace(':', '_')))
            with lock, open(RESULTS, 'a') as f:
                f.write(json.dumps(dict(tag=tag, side=side, level=p, bits=bits, ch=channels, rate=info[2], pcm=pcm,
                                        size=size, verified=not args.no_verify, status=status)) + '\n')
    finally:
        shutil.rmtree(d, ignore_errors=True)
    return bad


os.makedirs(args.work, exist_ok=True)
done = set()
if os.path.exists(RESULTS):
    done = {(r['tag'], r['side'], r['level']) for r in map(json.loads, open(RESULTS))}
exts = ('.wav', '.flac', '.aif', '.aiff', '.ape', '.wv', '.m4a')
if os.path.isdir(args.corpus):
    files = [os.path.join(args.corpus, f) for f in sorted(os.listdir(args.corpus)) if f.lower().endswith(exts) and f[0] != '.']
else:
    files = [args.corpus]
if args.limit:
    files = files[:args.limit]
variants = ['native'] + [v for v in args.derive.split(',') if v]
items = [(os.path.splitext(os.path.basename(f))[0], f, v) for f in files for v in variants]
with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
    bad = sum(pool.map(lambda i: job(i, done), items))

rows = [json.loads(l) for l in open(RESULTS)]
failed = [r for r in rows if r['status'] != 'ok']
print(f"PASS={len(rows) - len(failed)} FAIL={len(failed)}")
for r in failed[:30]:
    print('  ', r['tag'], r['side'], r['level'], r['status'])
sys.exit(1 if failed else 0)
