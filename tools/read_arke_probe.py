"""Decode the probe's pre-HUD pixel counters from an unscaled, lossless SDR screenshot (Pillow)."""
import argparse
import json
import struct


def read_counts(image):
    """Return the four counters and whether the screenshot has a bottom-left origin."""
    image = image.convert("RGB")
    width, height = image.size
    if width * height >= 1 << 24:
        raise ValueError("Pixel count exceeds the probe's 24-bit readout")
    signature = [(0, 255, 255), (255, 0, 255), (255, 255, 0), (255, 255, 255)]
    for flipped in (False, True):
        counts = []
        for row in range(4):
            y = height - 1 - (96 + row) if flipped else 96 + row
            if y < 0 or y >= height or width < 108:
                break
            if [image.getpixel((80 + x, y)) for x in range(4)] != signature:
                break
            bits = [image.getpixel((84 + x, y)) for x in range(24)]
            if any(color not in ((0, 0, 0), (255, 255, 255)) for color in bits):
                break
            counts.append(sum((color[0] == 255) << bit for bit, color in enumerate(bits)))
        if len(counts) == 4 and sum(counts) == width * height:
            return dict(zip(("mismatches", "native", "skyWritten", "skyPreserved"), counts)), flipped
    raise ValueError("Missing or incomplete GPU counters; use a native-resolution SDR capture")


def read_depths(image, flipped):
    pixels = image.convert("RGB")
    result = {}
    for i, distance in enumerate((256, 1024, 2048, 4096, 6000, 8191)):
        depths = []
        for row in (120 + i * 2, 121 + i * 2):
            y = image.height - 1 - row if flipped else row
            bits = [pixels.getpixel((80 + x, y)) for x in range(32)]
            if any(c not in ((0, 0, 0), (255, 255, 255)) for c in bits):
                raise ValueError("Missing GPU projection readout")
            word = sum((color[0] == 255) << bit for bit, color in enumerate(bits))
            depth, = struct.unpack("<f", struct.pack("<I", word))
            if not 0.99 < depth <= 1.000001:
                raise ValueError("Invalid R32F perspective depth")
            depths.append(depth)
        result[distance] = depths
    return result


def check_counts(counts, gate):
    if counts["mismatches"] or not counts["native"]:
        return False
    if gate == "off":
        return counts["skyPreserved"] > 0 and counts["skyWritten"] == 0
    if gate == "on":
        return counts["skyWritten"] > 0 and counts["skyPreserved"] == 0
    return counts["skyPreserved"] > 0 and counts["skyWritten"] > 0


if __name__ == "__main__":
    from PIL import Image

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("screenshot")
    parser.add_argument("--gate", choices=["split", "on", "off"], default="split")
    parser.add_argument("--depth", action="store_true", help="also decode the R32F projection ramp")
    args = parser.parse_args()
    with Image.open(args.screenshot) as image:
        counts, flipped = read_counts(image)
        if args.depth:
            print(json.dumps(read_depths(image, flipped)))
    print(json.dumps(counts))
    raise SystemExit(0 if check_counts(counts, args.gate) else 1)
