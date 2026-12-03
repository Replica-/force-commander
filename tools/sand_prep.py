# Texture-remake helpers for a Fooocus redraw of a tiling terrain texture (run with Fooocus's
# Python, which has numpy and PIL):
#   prep  IN OUT ROLLED   remove off-colour specks, flatten large light/dark patches (they would
#                         repeat visibly when the terrain tiles), and write a copy rolled by half
#                         (its seams in the middle) for Fooocus to heal
#   join  PREP HEALED OUT put the healed (rolled) image back and use it only near the edges, so
#                         the result tiles seamlessly
import sys
import numpy as np
from PIL import Image, ImageFilter


def load(p):
    return np.asarray(Image.open(p).convert("RGB")).astype(np.float32)


def save(a, p):
    Image.fromarray(np.clip(a + 0.5, 0, 255).astype(np.uint8)).save(p)


def prep(src, out, rolled):
    a = load(src)
    # Specks: pixels much bluer than the sand around them -> the local median.
    med = np.asarray(Image.fromarray(a.astype(np.uint8)).filter(ImageFilter.MedianFilter(9))).astype(np.float32)
    blueish = (a[..., 2] - a[..., 0]) - (med[..., 2] - med[..., 0]) > 18
    blueish = np.asarray(Image.fromarray((blueish * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(5))) > 0
    a[blueish] = med[blueish]
    # Large-scale shading: divide most of it out (keep 30%), keeping the mean colour.
    low = np.stack([np.asarray(Image.fromarray(a[..., c].astype(np.uint8)).filter(ImageFilter.GaussianBlur(90))).astype(np.float32)
                    for c in range(3)], -1)
    mean = a.reshape(-1, 3).mean(0)
    a = a * (mean / np.maximum(low, 1)) ** 0.7
    save(a, out)
    h, w = a.shape[:2]
    save(np.roll(a, (h // 2, w // 2), (0, 1)), rolled)
    print("specks fixed:", int(blueish.sum()), "px; mean colour", mean.round(1))


def join(prepped, healed, out):
    a = load(prepped)
    h, w = a.shape[:2]
    b = load(healed)
    if b.shape != a.shape:
        b = np.asarray(Image.fromarray(b.astype(np.uint8)).resize((w, h), Image.LANCZOS)).astype(np.float32)
    b = np.roll(b, (-(h // 2), -(w // 2)), (0, 1))
    # Match the healed copy's colour to the original (img2img drifts a little).
    b = b - b.reshape(-1, 3).mean(0) + a.reshape(-1, 3).mean(0)
    # Weight of the healed copy: 1 at the edges, 0 from `band` pixels in (smooth).
    band = w // 6
    y = np.minimum(np.arange(h), h - 1 - np.arange(h))[:, None]
    x = np.minimum(np.arange(w), w - 1 - np.arange(w))[None, :]
    d = np.minimum(y, x).astype(np.float32)
    t = np.clip(1 - d / band, 0, 1)
    t = t * t * (3 - 2 * t)
    save(a * (1 - t[..., None]) + b * t[..., None], out)
    print("joined ->", out)


def despeck(src, out, threshold="10"):
    """Off-colour specks -> the local median; wraps around the edges so tiling stays seamless."""
    a = load(src)
    h, w = a.shape[:2]
    p = 16
    big = np.pad(a, ((p, p), (p, p), (0, 0)), mode="wrap")
    med = np.asarray(Image.fromarray(big.astype(np.uint8)).filter(ImageFilter.MedianFilter(11))).astype(np.float32)
    lum = big.mean(-1) - med.mean(-1)
    hue = (big[..., 2] - big[..., 0]) - (med[..., 2] - med[..., 0])
    bad = (hue > float(threshold)) | (np.abs(lum) > 4 * float(threshold))
    bad = np.asarray(Image.fromarray((bad * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(5))) > 0
    big[bad] = med[bad]
    save(big[p:p + h, p:p + w], out)
    print("despeck:", int(bad[p:p + h, p:p + w].sum()), "px")


if __name__ == "__main__":
    {"prep": prep, "join": join, "despeck": despeck}[sys.argv[1]](*sys.argv[2:])
