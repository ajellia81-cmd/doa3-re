"""Remove the two perimeter strokes from the original iOS launcher art."""

import argparse
import math

from PIL import Image, ImageDraw, ImageFilter, ImageOps


def remove_green_stroke(icon):
    icon = icon.convert("RGBA")
    # Erosion follows the rounded silhouette, including pixels along the
    # image bounds. The inset also excludes the original silver inner line.
    alpha = icon.getchannel("A")
    inset = ImageOps.expand(alpha, 4).filter(ImageFilter.MinFilter(9)).crop(
        (4, 4, icon.width + 4, icon.height + 4)
    )
    source = icon.load()
    inner = inset.load()
    result = icon.copy()
    changed = 0
    for y in range(icon.height):
        for x in range(icon.width):
            red, green, blue, opacity = source[x, y]
            if not opacity or inner[x, y] >= 224 or green <= max(red, blue) + 8:
                continue
            # Extend the nearest interior artwork through the narrow stroke.
            # Keep the original silhouette and anti-aliasing.
            candidates = [
                (dx * dx + dy * dy, sx, sy)
                for dy in range(-6, 7)
                for dx in range(-6, 7)
                if 0 <= (sx := x + dx) < icon.width
                and 0 <= (sy := y + dy) < icon.height
                and inner[sx, sy] >= 224
            ]
            if candidates:
                _, sx, sy = min(candidates)
                result.putpixel((x, y), (*source[sx, sy][:3], opacity))
                changed += 1
    if not changed:
        raise ValueError("The original icon's green outline was not found.")
    return result


def remove_inner_stroke(icon):
    # The pinned source uses a rounded square. The faint inner stroke is
    # brighter at the top and narrower along the bottom, so a color key
    # would leave pieces behind and could affect artwork in the same colors.
    source = icon.load()
    result = icon.copy()
    radius = 40.0
    outside, inside = 5.0, 11.5

    def rgb_at(x, y):
        x0, y0 = math.floor(x), math.floor(y)
        fx, fy = x - x0, y - y0
        return tuple(
            (source[x0, y0][c] * (1 - fx) + source[x0 + 1, y0][c] * fx) * (1 - fy)
            + (source[x0, y0 + 1][c] * (1 - fx) + source[x0 + 1, y0 + 1][c] * fx) * fy
            for c in range(3)
        )
    for y in range(icon.height):
        for x in range(icon.width):
            edge_x = min(x + 0.5, icon.width - x - 0.5)
            edge_y = min(y + 0.5, icon.height - y - 0.5)
            nx, ny = max(radius - edge_x, 0), max(radius - edge_y, 0)
            length = math.hypot(nx, ny)
            depth = radius - length
            if not outside < depth < inside:
                continue
            nx = math.copysign(nx / length, icon.width * 0.5 - x)
            ny = math.copysign(ny / length, icon.height * 0.5 - y)
            exterior = rgb_at(x + nx * (outside - depth), y + ny * (outside - depth))
            interior = rgb_at(x + nx * (inside - depth), y + ny * (inside - depth))
            weight = (depth - outside) / (inside - outside)
            rgb = tuple(a + (b - a) * weight for a, b in zip(exterior, interior))
            original = source[x, y]
            if sum(original[:3]) <= sum(rgb):
                continue
            fade = min(1.0, depth - outside, inside - depth)
            corrected = tuple(round(a + (b - a) * fade) for a, b in zip(original[:3], rgb))
            result.putpixel((x, y), (*corrected, original[3]))
    return result


def render_icon(icon):
    result = remove_inner_stroke(remove_green_stroke(icon))
    size = 1024
    # Apply a clean silhouette without moving or scaling the artwork relative
    # to its original square. Build the mask at twice the output resolution.
    supersample = size * 2
    scale = supersample / icon.width
    edge = round(1.0 * scale)
    radius = round(34.0 * scale)
    mask = Image.new("L", (supersample, supersample))
    ImageDraw.Draw(mask).rounded_rectangle(
        (edge, edge, supersample - 1 - edge, supersample - 1 - edge),
        radius=radius,
        fill=255,
    )
    result = result.convert("RGB").resize((size, size), Image.Resampling.LANCZOS)
    result.putalpha(mask.resize(result.size, Image.Resampling.LANCZOS))
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original")
    parser.add_argument("output")
    args = parser.parse_args()
    with Image.open(args.original) as icon:
        render_icon(icon).save(args.output)


if __name__ == "__main__":
    main()
