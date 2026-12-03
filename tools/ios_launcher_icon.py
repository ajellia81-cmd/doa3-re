"""Remove the green outer stroke from the pinned original iOS launcher art."""

import argparse

from PIL import Image, ImageFilter, ImageOps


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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("original")
    parser.add_argument("output")
    args = parser.parse_args()
    with Image.open(args.original) as icon:
        result = remove_green_stroke(icon)
    result.resize((1024, 1024), Image.Resampling.LANCZOS).save(args.output)


if __name__ == "__main__":
    main()
