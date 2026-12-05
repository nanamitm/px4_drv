#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Regenerate the original USB/gear application icon (requires Pillow).

The checked-in ICO is used by normal builds; Pillow is only needed to edit it.
"""
import math
from pathlib import Path

from PIL import Image, ImageDraw


def render(size):
    scale = size * 4 / 256
    image = Image.new("RGBA", (size * 4, size * 4))
    draw = ImageDraw.Draw(image)

    def box(rect, radius, fill):
        draw.rounded_rectangle(tuple(round(v * scale) for v in rect), radius=round(radius * scale), fill=fill)

    box((8, 8, 248, 248), 50, "#208fa6")
    box((12, 12, 244, 244), 46, "#183849")
    # White USB plug and cable keep their silhouette at taskbar/title-bar sizes.
    box((65, 35, 119, 93), 7, "#c6e5ec")
    box((74, 45, 86, 61), 2, "#183849")
    box((98, 45, 110, 61), 2, "#183849")
    box((55, 77, 129, 149), 16, "#f3fafc")
    box((81, 141, 103, 193), 8, "#f3fafc")
    draw.arc(tuple(round(v * scale) for v in (82, 163, 168, 225)), 10, 180,
             fill="#f3fafc", width=max(1, round(18 * scale)))
    # Eight-tooth gear; the darker hub separates it from the USB symbol.
    points = []
    for tooth in range(8):
        for offset, radius in ((-0.5, 41), (-0.28, 54), (0.28, 54), (0.5, 41)):
            angle = (tooth + offset) * math.pi / 4
            points.append(((176 + math.cos(angle) * radius) * scale,
                           (175 + math.sin(angle) * radius) * scale))
    draw.polygon(points, fill="#46d4be")
    draw.ellipse(tuple(round(v * scale) for v in (153, 152, 199, 198)), fill="#183849")
    draw.ellipse(tuple(round(v * scale) for v in (166, 165, 186, 185)), fill="#b7f6e9")
    return image.resize((size, size), Image.Resampling.LANCZOS)


if __name__ == "__main__":
    output = Path(__file__).resolve().parents[1] / "src/DriverSetup_PX4/icon.ico"
    sizes = (16, 20, 24, 32, 40, 48, 64, 128, 256)
    images = [render(size) for size in sizes]
    images[-1].save(output, format="ICO", sizes=[(size, size) for size in sizes], append_images=images[:-1])
    print(output)
