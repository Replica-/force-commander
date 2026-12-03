# Reads game\fcfix.log from a run with FCFIX_DUMP_CAMERA=1 and "hold=" input steps, and
# reports per key hold: delay from key-down to the first camera change, time to full speed,
# and how long the camera keeps moving after key-up.
#   python -I tools\camera-response.py game\fcfix.log
import math
import re
import sys

state, seq, keys = {}, [], []
for line in open(sys.argv[1], encoding="utf-8", errors="replace"):
    m = re.search(r"camdump t=([\d.]+)ms(.*)", line)
    if m:
        state.update((k, float(v)) for k, v in re.findall(r"\+([0-9a-f]{2}):([-\d.e]+)", m.group(2)))
        seq.append((float(m.group(1)), dict(state)))
        continue
    m = re.search(r"key(down|up) (\d+) t=([\d.]+)ms", line)
    if m:
        keys.append((m.group(1), int(m.group(2)), float(m.group(3))))


def pose(s):
    yaw = math.degrees(math.atan2(s.get("0c", 0), s.get("04", 1)))
    return s.get("28", 0), s.get("30", 0), yaw


def at(t):
    """Camera pose at time t (last logged change at or before t)."""
    p = None
    for ts, s in seq:
        if ts > t:
            break
        p = pose(s)
    return p


for (kind, vk, t0), (kind2, _, t1) in zip(keys[0::2], keys[1::2]):
    if kind != "down" or kind2 != "up":
        continue
    rot = vk in (81, 69)  # Q / E turn; others move
    unit = "deg/s" if rot else "units/s"
    curve = []
    t = t0
    while t < t1 + 1000:
        a, b = at(t), at(t + 100)
        if a and b:
            v = (abs(b[2] - a[2]) if rot else math.hypot(b[0] - a[0], b[1] - a[1])) * 10
            curve.append((t - t0, v))
        t += 100
    top = max(v for _, v in curve)
    first = next((ms for ms, v in curve if v > 0.02 * top), None)
    reach = next((ms for ms, v in curve if v >= 0.9 * top), None)
    stop = next((ms for ms, v in curve if ms >= t1 - t0 and v < 0.02 * top), None)
    print(f"key {vk} held {t1 - t0:.0f} ms: moving after {first} ms, 90% speed after {reach} ms "
          f"(top {top:.0f} {unit}), stopped {None if stop is None else stop - (t1 - t0):.0f} ms after release")
    print("   speed per 100 ms:", " ".join(f"{v:.0f}" for _, v in curve))
