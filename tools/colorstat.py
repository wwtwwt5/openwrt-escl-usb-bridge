"""Report how much real color a scanned page contains (HSV saturation stats)."""
import sys

from PIL import Image

for path in sys.argv[1:]:
    im = Image.open(path)
    print(f"{path}: mode={im.mode} size={im.size}")
    hsv = im.convert("RGB").resize((im.width // 4, im.height // 4)).convert("HSV")
    h, s, v = hsv.split()
    sat = list(s.getdata())
    val = list(v.getdata())
    n = len(sat)
    # ignore near-white paper and near-black ink when judging color
    mid = [x for x, b in zip(sat, val) if 40 < b < 245]
    colored = sum(1 for x, b in zip(sat, val) if x > 60 and b > 40)
    print(f"  mean saturation={sum(sat) / n:.1f}/255  colored pixels (S>60)={colored / n * 100:.2f}%"
          f"  max S among non-paper pixels={max(mid) if mid else 0}")
    hues = [hh for hh, x, b in zip(h.getdata(), sat, val) if x > 60 and b > 40]
    if hues:
        bins = {"red": 0, "yellow": 0, "green": 0, "cyan": 0, "blue": 0, "magenta": 0}
        names = list(bins)
        for hh in hues:
            bins[names[int(((hh / 255 * 360) + 30) % 360 // 60)]] += 1
        print("  hue mix of colored pixels:", {k: f"{c / len(hues) * 100:.0f}%" for k, c in bins.items() if c})
