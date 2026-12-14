# pixdiff A.png B.png DIFF.png -> JSON: differing pixels (any channel off by more than 2), boxes of differing rows
import sys, json
from PIL import Image
import numpy as np
a = np.asarray(Image.open(sys.argv[1]).convert("RGB")); b = np.asarray(Image.open(sys.argv[2]).convert("RGB"))
h, w = max(a.shape[0], b.shape[0]), max(a.shape[1], b.shape[1])
pa = np.zeros((h, w, 3), np.uint8); pb = pa.copy(); pa[:a.shape[0], :a.shape[1]] = a; pb[:b.shape[0], :b.shape[1]] = b
d = (np.abs(pa.astype(np.int16) - pb).max(axis=2) > 2)
rows = np.where(d.any(axis=1))[0]
bands = []
for r in rows:
    if bands and r <= bands[-1][1] + 8: bands[-1][1] = int(r)
    else: bands.append([int(r), int(r)])
gray = (pa.mean(axis=2) * 0.3 + 170).astype(np.uint8)
img = np.stack([gray] * 3, axis=2); img[d] = [255, 0, 0]
Image.fromarray(img).save(sys.argv[3])
print(json.dumps({"size_a": [int(a.shape[1]), int(a.shape[0])], "size_b": [int(b.shape[1]), int(b.shape[0])],
  "diff_pixels": int(d.sum()), "diff_pct": round(100 * float(d.mean()), 4), "bands": bands[:12]}))
