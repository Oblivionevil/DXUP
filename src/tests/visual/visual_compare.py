#!/usr/bin/env python3
"""Compare two images the way the DXUP test apps do, and say where they differ.

Formats read, both of which this repository already writes:

  P6 PPM        d3d9_test_app.cpp writeImage() writes "P6\\n64 48\\n255\\n" and
                three bytes per pixel. 64x48 in the current scenes. A P6 file
                carries NO alpha, so the alpha byte the suite's own comparison
                covers (d3d9_test_app.cpp:5690-5693) cannot be checked here: a
                stored-PPM gate is an RGB gate only.

  raw .ref      d3d8_test_app.cpp writeReference() writes the DWORD array the
                back buffer was read into, with no header at all: one 32-bit
                little-endian 0xAARRGGBB per pixel, which on disk is the byte
                order B, G, R, A. readReference() reads exactly kWidth*kHeight*4
                bytes (64*48*4 = 12288, kWidth and kHeight at d3d8_test_app.cpp
                :20-21) and ignores anything after them, and so does this
                script: a longer file is accepted, a shorter one is not. The
                extension decides the format first, the P6 magic only after it,
                so a .ref whose first texel happens to start with the bytes "P6"
                is still read as raw 32-bit.

The rule is the one the test apps use: the difference of a pixel is its largest
absolute channel difference, a pixel counts as differing when that exceeds
--tolerance, and the image fails when the share of differing pixels exceeds
--max-differing-pct. The default 0.5% is reference.size()/200, the budget the
Direct3D 9 and 8 comparisons apply (d3d9_test_app.cpp:5698).

The TOLERANCE is not shared, though: every scene carries its own. The Scene
struct defaults to 2 (d3d9_test_app.cpp:167, d3d8_test_app.cpp:86), and kScenes
overrides it with 3, 6, 20 and even 80 for msaa_resolve (:3879). A pair the
suite calls ok will therefore fail here at the default 2, because the tool
cannot read the scene table; pass --tolerance per scene (the suite writes its
tolerance in the line that names the mismatch), or compare with the value that
line reports.

Exit codes:
  0  identical within tolerance
  1  corruption: too many pixels differ
  2  unreadable input, the two images are not the same size, or an output path
     that cannot be written
"""

import argparse
import json
import os
import sys


class Image:
    def __init__(self, width, height, channels, pixels, fmt):
        self.width = width
        self.height = height
        self.channels = channels
        self.pixels = pixels  # list of tuples, channels long, R first
        self.format = fmt


def read_ppm(data, path):
    tokens = []
    index = 0
    while len(tokens) < 4:
        while index < len(data) and data[index:index + 1].isspace():
            index += 1
        if index < len(data) and data[index:index + 1] == b'#':
            while index < len(data) and data[index:index + 1] not in (b'\n', b'\r'):
                index += 1
            continue
        start = index
        while index < len(data) and not data[index:index + 1].isspace():
            index += 1
        if start == index:
            raise ValueError("%s: truncated PPM header" % path)
        tokens.append(data[start:index])
    # One whitespace byte separates the header from the body, and a CRLF counts
    # as one separator, not two: advancing a single byte past "255\r\n" would
    # start the body on the "\n" and shift every pixel by one byte.
    if data[index:index + 2] == b'\r\n':
        index += 2
    elif data[index:index + 1].isspace():
        index += 1
    else:
        raise ValueError("%s: no whitespace after maxval" % path)
    if tokens[0] != b'P6':
        raise ValueError("%s: PPM magic is %r, only P6 (binary RGB) is read"
                         % (path, tokens[0].decode("latin-1")))
    width, height, maxval = int(tokens[1]), int(tokens[2]), int(tokens[3])
    if maxval != 255:
        raise ValueError("%s: maxval is %d, only 8-bit samples are read" % (path, maxval))
    expected = width * height * 3
    body = data[index:]
    if len(body) < expected:
        raise ValueError("%s: %d pixel bytes, expected %d" % (path, len(body), expected))
    pixels = [tuple(body[i:i + 3]) for i in range(0, expected, 3)]
    return Image(width, height, 3, pixels, "PPM P6")


def read_raw(data, path, width, height):
    expected = width * height * 4
    if len(data) < expected:
        raise ValueError("%s: %d bytes, need %d for %dx%d raw 32-bit (0xAARRGGBB little-endian)"
                         % (path, len(data), expected, width, height))
    # readReference() only ever needs kWidth*kHeight*4 bytes; anything past
    # them is not a texel and is not read.
    pixels = [(data[i + 2], data[i + 1], data[i], data[i + 3])
              for i in range(0, expected, 4)]
    return Image(width, height, 4, pixels, "raw 32-bit BGRA")


def load(path, ref_size):
    try:
        with open(path, "rb") as handle:
            data = handle.read()
    except OSError as error:
        raise ValueError("%s: %s" % (path, error.strerror or error))
    width, height = ref_size
    # The extension wins over the magic: a raw .ref is a texel dump with no
    # header, so its first two bytes are just the blue and green of texel (0,0)
    # and can spell "P6" by accident.
    lower = path.lower()
    if lower.endswith(".ref"):
        return read_raw(data, path, width, height)
    if lower.endswith((".ppm", ".pnm")):
        return read_ppm(data, path)
    if data[:2] == b'P6':
        return read_ppm(data, path)
    if len(data) == width * height * 4:
        return read_raw(data, path, width, height)
    raise ValueError("%s: neither a P6 PPM nor a %dx%d raw .ref (%d bytes)"
                     % (path, width, height, len(data)))


def main():
    parser = argparse.ArgumentParser(
        description="Compare two reference/current images and locate the differences.",
        epilog="Exit 0 identical within tolerance, 1 corruption, 2 unreadable input or size mismatch.",
    )
    parser.add_argument("--reference", required=True, help="the image that is expected")
    parser.add_argument("--current", required=True, help="the image under test")
    parser.add_argument("--tolerance", type=int, default=2,
                        help="per-channel difference that still counts as equal. The default "
                             "2 is only the Scene struct's default: kScenes overrides it per "
                             "scene (3, 6, 20, 80), so pass the scene's own value)")
    parser.add_argument("--max-differing-pct", type=float, default=0.5,
                        help="share of differing pixels that still passes (default: 0.5 = size/200)")
    parser.add_argument("--tile", type=int, default=16,
                        help="tile size for the worst-tile report (default: 16)")
    parser.add_argument("--json", dest="json_out", default=None,
                        help="write the result as JSON to this path")
    parser.add_argument("--diff-image", default=None,
                        help="write a PPM that paints differing pixels magenta over a dimmed reference")
    parser.add_argument("--ref-size", default="64x48",
                        help="size of a raw .ref file, kWidth x kHeight (default: 64x48)")
    args = parser.parse_args()

    if args.tolerance < 0:
        sys.stderr.write("usage error: --tolerance must not be negative\n")
        return 2
    if not 0.0 <= args.max_differing_pct <= 100.0:
        sys.stderr.write("usage error: --max-differing-pct must be between 0 and 100\n")
        return 2
    if args.tile < 1:
        sys.stderr.write("usage error: --tile must be at least 1\n")
        return 2
    try:
        ref_width, ref_height = (int(part) for part in args.ref_size.lower().split("x"))
        if ref_width < 1 or ref_height < 1:
            raise ValueError
    except ValueError:
        sys.stderr.write("usage error: --ref-size must look like WxH\n")
        return 2

    try:
        reference = load(args.reference, (ref_width, ref_height))
        current = load(args.current, (ref_width, ref_height))
    except ValueError as error:
        sys.stderr.write("error: %s\n" % error)
        return 2

    if (reference.width, reference.height) != (current.width, current.height):
        sys.stderr.write("error: size mismatch, reference is %dx%d and current is %dx%d\n"
                         % (reference.width, reference.height, current.width, current.height))
        return 2

    width, height = reference.width, reference.height
    channels = min(reference.channels, current.channels)
    if reference.channels != current.channels:
        sys.stderr.write("note: reference has %d channels and current %d, comparing the first %d\n"
                         % (reference.channels, current.channels, channels))

    tiles_x = (width + args.tile - 1) // args.tile
    tiles_y = (height + args.tile - 1) // args.tile
    tile_counts = [0] * (tiles_x * tiles_y)
    differing = 0
    worst = -1
    worst_at = (0, 0)
    worst_pair = ((0,) * channels, (0,) * channels)
    box = None

    for y in range(height):
        row = y * width
        for x in range(width):
            ref = reference.pixels[row + x]
            cur = current.pixels[row + x]
            delta = 0
            for channel in range(channels):
                difference = abs(ref[channel] - cur[channel])
                if difference > delta:
                    delta = difference
            if delta > worst:
                worst = delta
                worst_at = (x, y)
                worst_pair = (ref, cur)
            if delta > args.tolerance:
                differing += 1
                tile_counts[(y // args.tile) * tiles_x + (x // args.tile)] += 1
                if box is None:
                    box = [x, y, x, y]
                else:
                    box[0] = min(box[0], x)
                    box[1] = min(box[1], y)
                    box[2] = max(box[2], x)
                    box[3] = max(box[3], y)

    total = width * height
    share = 100.0 * differing / total if total else 0.0
    limit = total * args.max_differing_pct / 100.0
    passed = differing <= limit
    exit_code = 0 if passed else 1

    worst_tile = None
    if differing:
        index = max(range(len(tile_counts)), key=lambda i: (tile_counts[i], -i))
        worst_tile = {
            "x": (index % tiles_x) * args.tile,
            "y": (index // tiles_x) * args.tile,
            "count": tile_counts[index],
        }
        worst_tile["width"] = min(args.tile, width - worst_tile["x"])
        worst_tile["height"] = min(args.tile, height - worst_tile["y"])

    def colour(values):
        return "rgba(%s)" % ",".join(str(value) for value in values)

    print("reference : %s  %dx%d  %s  %d channels"
          % (args.reference, reference.width, reference.height, reference.format, reference.channels))
    print("current   : %s  %dx%d  %s  %d channels"
          % (args.current, current.width, current.height, current.format, current.channels))
    print("tolerance : %d per channel      budget: %.3f%% = %.1f pixels of %d"
          % (args.tolerance, args.max_differing_pct, limit, total))
    print("differing : %d pixels (%.3f%%)   worst channel difference: %d at (%d,%d)"
          % (differing, share, max(worst, 0), worst_at[0], worst_at[1]))
    if worst > args.tolerance:
        print("            worst pixel: reference %s, current %s"
              % (colour(worst_pair[0][:channels]), colour(worst_pair[1][:channels])))
    if box is not None:
        span = "whole frame" if box == [0, 0, width - 1, height - 1] else "region"
        edge = (box[0] == 0) + (box[1] == 0) + (box[2] == width - 1) + (box[3] == height - 1)
        if span == "region" and edge == 1:
            span = "one border"
        print("            differing box: %d,%d .. %d,%d (%s)" % (box[0], box[1], box[2], box[3], span))
        print("            tiles %dx%d of %d: worst tile (%d,%d) %dx%d holds %d differing (%.1f%%); %d of %d tiles affected"
              % (tiles_x, tiles_y, args.tile, worst_tile["x"], worst_tile["y"],
                 worst_tile["width"], worst_tile["height"], worst_tile["count"],
                 100.0 * worst_tile["count"] / (worst_tile["width"] * worst_tile["height"]),
                 sum(1 for count in tile_counts if count), len(tile_counts)))
    else:
        print("            no differing pixel")
    print("verdict   : %s" % ("identical within tolerance" if passed else
                              "CORRUPTION, %.3f%% differs against a %.3f%% budget" % (share, args.max_differing_pct)))

    if args.diff_image:
        rows = []
        for y in range(height):
            row = bytearray()
            for x in range(width):
                ref = reference.pixels[y * width + x]
                cur = current.pixels[y * width + x]
                delta = max(abs(ref[channel] - cur[channel]) for channel in range(channels))
                if delta > args.tolerance:
                    row += bytes((255, 0, 255))
                else:
                    row += bytes((ref[channel] * 255 // 1000 for channel in range(3)))
            rows.append(bytes(row))
        try:
            with open(args.diff_image, "wb") as handle:
                handle.write(b"P6\n%d %d\n255\n" % (width, height))
                handle.write(b"".join(rows))
        except OSError as error:
            # A writer that cannot write is a usage error, not a verdict: exit 1
            # means "the pixels differ" and must never mean "the report failed".
            sys.stderr.write("usage error: cannot write %s: %s\n"
                             % (args.diff_image, error.strerror or error))
            return 2

    if args.json_out:
        payload = {
            "reference": args.reference,
            "current": args.current,
            "width": width,
            "height": height,
            "tolerance": args.tolerance,
            "max_differing_pct": args.max_differing_pct,
            "tile": args.tile,
            "differing": differing,
            "differing_pct": round(share, 6),
            "worst": worst,
            "worst_at": list(worst_at),
            "worst_pixel": {
                "reference": list(worst_pair[0][:channels]),
                "current": list(worst_pair[1][:channels]),
            },
            "differing_box": box,
            "worst_tile": worst_tile,
            "tiles": {"cols": tiles_x, "rows": tiles_y, "affected": sum(1 for count in tile_counts if count)},
            "pass": passed,
            "exit_code": exit_code,
        }
        try:
            with open(args.json_out, "w", encoding="utf-8") as handle:
                json.dump(payload, handle, indent=2)
                handle.write("\n")
        except OSError as error:
            sys.stderr.write("usage error: cannot write %s: %s\n"
                             % (args.json_out, error.strerror or error))
            return 2

    return exit_code


if __name__ == "__main__":
    sys.exit(main())
