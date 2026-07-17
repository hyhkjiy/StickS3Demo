#!/usr/bin/env python3
"""Prepare static Moku screens plus a simple desktop-animation sprite sheet."""

from __future__ import annotations

import json
from io import BytesIO
from pathlib import Path

from PIL import Image, ImageEnhance, ImageFilter


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "assets/design/moku-screen-states-v1.png"
SCREEN_DIR = ROOT / "assets/moku/screens"
PET_MANIFEST = ROOT / "assets/moku/pet.json"
SPRITESHEET = ROOT / "assets/moku/spritesheet.png"
HEADER = ROOT / "include/moku_images.h"
SOURCE_CPP = ROOT / "src/moku_images.cpp"

SCREEN_SIZE = (135, 240)
BACKGROUND_CUTOFF = 24
FRAMES_PER_STATE = 6

# Bounding boxes of the nine dark portrait panels in the generated 1024x1536 sheet.
PANELS = (
    ("IDLE", (37, 61, 309, 515)),
    ("HAPPY", (373, 61, 645, 515)),
    ("LISTENING", (709, 61, 981, 515)),
    ("WORKING", (37, 579, 309, 1001)),
    ("ANGRY", (373, 579, 645, 1001)),
    ("DIZZY", (709, 579, 981, 1001)),
    ("SLEEPY", (37, 1065, 309, 1487)),
    ("SLEEPING", (373, 1066, 645, 1487)),
    ("WAKING", (709, 1065, 981, 1487)),
)

# dx, dy, scale-x, scale-y, rotation-degrees. Each state intentionally uses
# only subtle transforms so the generated frames stay visually consistent.
ANIMATIONS = {
    "IDLE": {
        "fps": 6,
        "loop": True,
        "next": None,
        "transforms": (
            (0, 0, 1.00, 1.00, 0),
            (0, 0, 1.00, 1.01, 0),
            (0, -1, 1.00, 1.02, 0),
            (0, -1, 1.00, 1.01, 0),
            (0, 0, 1.00, 1.00, 0),
            (0, 0, 1.00, 0.99, 0),
        ),
    },
    "HAPPY": {
        "fps": 12,
        "loop": False,
        "next": "idle",
        "transforms": (
            (0, 2, 1.00, 0.97, 0),
            (0, -4, 1.00, 1.03, -1),
            (0, -9, 1.00, 1.04, 0),
            (0, -5, 1.00, 1.03, 1),
            (0, 0, 1.00, 1.00, 0),
            (0, 2, 1.02, 0.98, 0),
        ),
    },
    "LISTENING": {
        "fps": 8,
        "loop": True,
        "next": None,
        "transforms": (
            (-1, 0, 1.00, 1.00, -1),
            (0, -1, 1.00, 1.01, 0),
            (1, 0, 1.00, 1.00, 1),
            (1, 0, 1.00, 1.01, 1),
            (0, -1, 1.00, 1.01, 0),
            (-1, 0, 1.00, 1.00, -1),
        ),
    },
    "WORKING": {
        "fps": 10,
        "loop": True,
        "next": None,
        "transforms": (
            (-1, 0, 1.00, 1.00, 0),
            (0, 1, 1.00, 1.00, 0),
            (1, 0, 1.00, 1.00, 0),
            (0, 1, 1.00, 1.00, 0),
            (-1, 0, 1.00, 1.00, 0),
            (0, 0, 1.00, 1.00, 0),
        ),
    },
    "ANGRY": {
        "fps": 15,
        "loop": False,
        "next": "dizzy",
        "transforms": (
            (-3, 0, 1.02, 1.00, -1),
            (3, 0, 1.03, 1.00, 1),
            (-2, 0, 1.04, 1.00, -1),
            (2, 0, 1.04, 1.00, 1),
            (-1, 0, 1.03, 1.00, 0),
            (0, 0, 1.02, 1.00, 0),
        ),
    },
    "DIZZY": {
        "fps": 10,
        "loop": False,
        "next": "idle",
        "transforms": (
            (-2, 0, 1.00, 1.00, -3),
            (0, -1, 1.00, 1.00, -1),
            (2, 0, 1.00, 1.00, 2),
            (2, 1, 1.00, 0.99, 3),
            (0, 0, 1.00, 1.00, 1),
            (-2, 1, 1.00, 0.99, -2),
        ),
    },
    "SLEEPY": {
        "fps": 7,
        "loop": False,
        "next": "sleeping",
        "transforms": (
            (0, -1, 1.00, 1.01, 0),
            (0, 0, 1.01, 1.00, 0),
            (0, 1, 1.02, 0.98, 0),
            (0, 2, 1.03, 0.96, 0),
            (0, 3, 1.04, 0.94, 0),
            (0, 4, 1.05, 0.92, 0),
        ),
    },
    "SLEEPING": {
        "fps": 4,
        "loop": True,
        "next": None,
        "transforms": (
            (0, 1, 1.00, 0.99, 0),
            (0, 0, 1.00, 1.00, 0),
            (0, -1, 1.00, 1.01, 0),
            (0, -1, 1.00, 1.02, 0),
            (0, 0, 1.00, 1.01, 0),
            (0, 1, 1.00, 1.00, 0),
        ),
    },
    "WAKING": {
        "fps": 12,
        "loop": False,
        "next": "idle",
        "transforms": (
            (0, 6, 1.04, 0.94, 0),
            (0, 3, 1.03, 0.97, 0),
            (0, 0, 1.01, 1.01, 0),
            (0, -4, 1.00, 1.04, 0),
            (0, -2, 1.00, 1.02, 0),
            (0, 0, 1.00, 1.00, 0),
        ),
    },
}


def crop_to_screen(panel: Image.Image) -> Image.Image:
    """Center-crop to 9:16 before downsampling to the physical LCD size."""
    target_ratio = SCREEN_SIZE[0] / SCREEN_SIZE[1]
    width, height = panel.size
    source_ratio = width / height

    if source_ratio > target_ratio:
        crop_width = round(height * target_ratio)
        left = (width - crop_width) // 2
        panel = panel.crop((left, 0, left + crop_width, height))
    elif source_ratio < target_ratio:
        crop_height = round(width / target_ratio)
        top = (height - crop_height) // 2
        panel = panel.crop((0, top, width, top + crop_height))

    panel = panel.resize(SCREEN_SIZE, Image.Resampling.LANCZOS)
    panel = ImageEnhance.Contrast(panel).enhance(1.05)
    return panel.filter(ImageFilter.UnsharpMask(radius=0.6, percent=115, threshold=3))


def make_dark_background_transparent(screen: Image.Image) -> Image.Image:
    """Remove the baked dark backdrop while preserving black-composited subject pixels.

    The LCD is cleared to black before drawing. Fully transparent background pixels
    therefore reproduce the original black composition without relying on partial
    alpha blending, which is not guaranteed on a write-only ST7789 panel.
    """
    rgba = screen.convert("RGBA")
    pixels = []
    for red, green, blue, _ in rgba.getdata():
        alpha = 0 if max(red, green, blue) < BACKGROUND_CUTOFF else 255
        pixels.append((red, green, blue, alpha))
    rgba.putdata(pixels)
    return rgba


def transform_frame(
    screen: Image.Image,
    transform: tuple[int, int, float, float, float],
) -> Image.Image:
    """Transform the visible character around its bottom-center anchor."""
    dx, dy, scale_x, scale_y, angle = transform
    alpha = screen.getchannel("A")
    bounds = alpha.getbbox()
    if bounds is None:
        return Image.new("RGBA", SCREEN_SIZE)

    subject = screen.crop(bounds)
    width = max(1, round(subject.width * scale_x))
    height = max(1, round(subject.height * scale_y))
    subject = subject.resize((width, height), Image.Resampling.BICUBIC)
    if angle:
        subject = subject.rotate(
            angle,
            resample=Image.Resampling.BICUBIC,
            expand=True,
        )

    center_x = (bounds[0] + bounds[2]) // 2
    baseline_y = bounds[3]
    left = round(center_x - subject.width / 2 + dx)
    top = round(baseline_y - subject.height + dy)

    frame = Image.new("RGBA", SCREEN_SIZE)
    frame.alpha_composite(subject, (left, top))
    return frame


def encode_png(image: Image.Image) -> bytes:
    buffer = BytesIO()
    image.save(buffer, format="PNG", optimize=True, compress_level=9)
    return buffer.getvalue()


def build_animation_package(screens: dict[str, Image.Image]) -> dict[str, list[bytes]]:
    """Build the desktop sheet and return the same individual frames for firmware."""
    rows = len(PANELS)
    sheet = Image.new(
        "RGBA",
        (SCREEN_SIZE[0] * FRAMES_PER_STATE, SCREEN_SIZE[1] * rows),
    )
    manifest_animations = {}
    encoded_frames: dict[str, list[bytes]] = {}

    for row, (state, _) in enumerate(PANELS):
        animation = ANIMATIONS[state]
        transforms = animation["transforms"]
        if len(transforms) != FRAMES_PER_STATE:
            raise ValueError(f"{state} must define {FRAMES_PER_STATE} transforms")

        state_frames = []
        for column, transform in enumerate(transforms):
            frame = transform_frame(screens[state], transform)
            state_frames.append(encode_png(frame))
            sheet.alpha_composite(
                frame,
                (column * SCREEN_SIZE[0], row * SCREEN_SIZE[1]),
            )
        encoded_frames[state] = state_frames

        manifest_animations[state.lower()] = {
            "row": row,
            "frames": FRAMES_PER_STATE,
            "fps": animation["fps"],
            "loop": animation["loop"],
            "next": animation["next"],
        }

    SPRITESHEET.parent.mkdir(parents=True, exist_ok=True)
    sheet.save(SPRITESHEET, format="PNG", optimize=True, compress_level=9)

    manifest = {
        "format": "sticks3-pet",
        "version": 1,
        "name": "Moku",
        "screen": {"width": SCREEN_SIZE[0], "height": SCREEN_SIZE[1]},
        "sprite": {
            "path": "spritesheet.png",
            "frameWidth": SCREEN_SIZE[0],
            "frameHeight": SCREEN_SIZE[1],
            "columns": FRAMES_PER_STATE,
            "rows": rows,
        },
        "animations": manifest_animations,
    }
    PET_MANIFEST.write_text(
        json.dumps(manifest, indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    print(f"spritesheet {sheet.width}x{sheet.height} {SPRITESHEET.stat().st_size} bytes")
    return encoded_frames


def cpp_identifier(state: str, frame: int) -> str:
    return f"kMoku{state.title()}Frame{frame}Png"


def format_cpp_array(identifier: str, data: bytes) -> str:
    lines = []
    for offset in range(0, len(data), 16):
        chunk = data[offset : offset + 16]
        lines.append("    " + ", ".join(f"0x{byte:02x}" for byte in chunk) + ",")
    body = "\n".join(lines)
    return f"alignas(4) const uint8_t {identifier}[] PROGMEM = {{\n{body}\n}};\n"


def main() -> None:
    if not SOURCE.exists():
        raise SystemExit(f"Missing source sheet: {SOURCE}")

    SCREEN_DIR.mkdir(parents=True, exist_ok=True)
    sheet = Image.open(SOURCE).convert("RGB")
    screens: dict[str, Image.Image] = {}

    for state, bounds in PANELS:
        screen = make_dark_background_transparent(crop_to_screen(sheet.crop(bounds)))
        output = SCREEN_DIR / f"{state.lower()}.png"
        screen.save(output, format="PNG", optimize=True, compress_level=9)
        data = output.read_bytes()
        screens[state] = screen
        print(f"{state:10s} {screen.size[0]}x{screen.size[1]} {len(data):6d} bytes")

    encoded_frames = build_animation_package(screens)

    enum_values = ",\n".join(
        f"  {state.title()} = {index}" for index, (state, _) in enumerate(PANELS)
    )

    HEADER.write_text(
        f"""#pragma once

#include <stddef.h>
#include <stdint.h>

enum class MokuState : uint8_t {{
{enum_values},
  Count = {len(PANELS)}
}};

struct MokuFrame {{
  const uint8_t* png;
  size_t size;
}};

struct MokuAnimation {{
  const char* name;
  const MokuFrame* frames;
  uint8_t frameCount;
  uint8_t fps;
  bool loop;
  MokuState nextState;
}};

extern const MokuAnimation kMokuAnimations[];
extern const size_t kMokuAnimationCount;
""",
        encoding="utf-8",
    )

    cpp_parts = [
        '#include <Arduino.h>\n\n#include "moku_images.h"\n',
    ]
    frame_table_names = {}
    for state, _ in PANELS:
        entries = []
        for frame, data in enumerate(encoded_frames[state]):
            identifier = cpp_identifier(state, frame)
            cpp_parts.append(format_cpp_array(identifier, data))
            entries.append(f"    {{{identifier}, sizeof({identifier})}},")
        table_name = f"kMoku{state.title()}Frames"
        frame_table_names[state] = table_name
        cpp_parts.append(
            f"const MokuFrame {table_name}[] = {{\n"
            + "\n".join(entries)
            + "\n};\n"
        )

    animation_entries = []
    for state, _ in PANELS:
        animation = ANIMATIONS[state]
        next_state = animation["next"]
        next_value = (
            f"MokuState::{next_state.title()}" if next_state else "MokuState::Count"
        )
        animation_entries.append(
            f'    {{"{state}", {frame_table_names[state]}, {FRAMES_PER_STATE}, '
            f'{animation["fps"]}, {str(animation["loop"]).lower()}, {next_value}}},'
        )

    animation_table = "\n".join(animation_entries)
    cpp_parts.append(
        f"""
const MokuAnimation kMokuAnimations[] = {{
{animation_table}
}};

const size_t kMokuAnimationCount =
    sizeof(kMokuAnimations) / sizeof(kMokuAnimations[0]);

static_assert(kMokuAnimationCount == static_cast<size_t>(MokuState::Count),
              "Moku animation table must match MokuState");
"""
    )
    SOURCE_CPP.write_text("\n".join(cpp_parts), encoding="utf-8")


if __name__ == "__main__":
    main()
