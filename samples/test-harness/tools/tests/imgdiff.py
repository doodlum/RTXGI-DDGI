# usage: imgdiff.py a.png b.png [out.png] : mean and 95th percentile absolute difference (0-255) over the left 62% (no UI panel), and relative luminance error
import sys
from PIL import Image, ImageChops
import numpy as np
a = Image.open(sys.argv[1]).convert('RGB'); b = Image.open(sys.argv[2]).convert('RGB')
w, h = a.size; box = (0, 0, int(w * 0.62), h)
A = np.asarray(a.crop(box)).astype(np.float32); B = np.asarray(b.crop(box)).astype(np.float32)
d = np.abs(A - B)
la = A.mean(axis=2); lb = B.mean(axis=2)
print("mean abs %.2f  p95 %.1f  max %.0f  mean luminance %.1f vs %.1f (%.1f%%)  pixels over 16: %.2f%%" % (d.mean(), np.percentile(d, 95), d.max(), la.mean(), lb.mean(), 100.0 * (la.mean() - lb.mean()) / max(lb.mean(), 1e-3), 100.0 * (d.max(axis=2) > 16).mean()))
if len(sys.argv) > 3:
    Image.fromarray(np.clip(d * 4, 0, 255).astype(np.uint8)).save(sys.argv[3])
