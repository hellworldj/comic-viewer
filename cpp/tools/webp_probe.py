import os, sys, traceback
from PIL import Image

d = sys.argv[1]
files = sorted([f.path for f in os.scandir(d) if f.is_file() and f.name.lower().endswith('.webp')])
ok, fail = [], []
for p in files:
    try:
        with Image.open(p) as im:
            w, h = im.size
            nf = getattr(im, 'n_frames', 1)
            im.load()
            ok.append((os.path.basename(p), os.path.getsize(p), w, h, nf))
    except Exception as e:
        fail.append((os.path.basename(p), os.path.getsize(p), type(e).__name__, str(e)[:80]))

print(f'files={len(files)} ok={len(ok)} fail={len(fail)}')
if ok:
    big = [r for r in ok if r[1] > 3_000_000]
    print(f'  >3MB: {len(big)}')
    mp = sorted(ok, key=lambda r: -r[2] * r[3])[:5]
    for n, s, w, h, nf in mp:
        print(f'  maxpix {w}x{h} frames={nf} {s/1e6:.2f}MB {n}')
    anim = [r for r in ok if r[4] > 1]
    print(f'  animated: {len(anim)}')
for n, s, t, m in fail[:15]:
    print(f'  FAIL {n} {s/1e6:.2f}MB {t}: {m}')
