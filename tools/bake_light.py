# Bakes relief lighting into a colour texture from DeepBump maps (normal map OpenGL-style,
# green = up; curvature 0.5 = flat), keeping the texture's average brightness:
#   python bake_light.py COLOR NORMALS CURVATURE OUT [--strength 0.45] [--bump 2.5]
#                        [--cavity 0.6] [--azimuth 135] [--elevation 50]
# azimuth: where the light comes from, degrees counter-clockwise from +x (135 = upper left).
import argparse
import numpy as np
from PIL import Image

ap = argparse.ArgumentParser()
ap.add_argument("color")
ap.add_argument("normals")
ap.add_argument("curvature")
ap.add_argument("out")
ap.add_argument("--strength", type=float, default=0.45)  # how much of the light is directional
ap.add_argument("--bump", type=float, default=2.5)       # exaggerate the normals' slopes
ap.add_argument("--cavity", type=float, default=0.6)     # darken grooves / lighten crests
ap.add_argument("--azimuth", type=float, default=135)
ap.add_argument("--elevation", type=float, default=50)
a = ap.parse_args()

col = np.asarray(Image.open(a.color).convert("RGB")).astype(np.float32)
h, w = col.shape[:2]
nrm = np.asarray(Image.open(a.normals).convert("RGB").resize((w, h), Image.LANCZOS)).astype(np.float32) / 127.5 - 1
cur = np.asarray(Image.open(a.curvature).convert("L").resize((w, h), Image.LANCZOS)).astype(np.float32) / 255

nx, ny, nz = nrm[..., 0] * a.bump, nrm[..., 1] * a.bump, np.maximum(nrm[..., 2], 0.05)
ln = np.sqrt(nx * nx + ny * ny + nz * nz)
nx, ny, nz = nx / ln, ny / ln, nz / ln
az, el = np.radians(a.azimuth), np.radians(a.elevation)
L = np.array([np.cos(el) * np.cos(az), np.cos(el) * np.sin(az), np.sin(el)])
ndl = np.maximum(nx * L[0] + ny * L[1] + nz * L[2], 0) / L[2]  # 1 on flat ground
shade = (1 - a.strength) + a.strength * ndl
shade *= 1 + a.cavity * (cur - 0.5)
shade /= shade.mean()
out = np.clip(col * shade[..., None] + 0.5, 0, 255).astype(np.uint8)
Image.fromarray(out).save(a.out)
print(f"{a.out}: shade range {shade.min():.2f}..{shade.max():.2f}")
