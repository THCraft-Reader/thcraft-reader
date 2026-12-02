"""Build the Sakura home images for the SD card (requires Pillow).

Each output is a full-screen 1-bit BMP: the background with Sakura's head
turned toward one sign and one petal frame drawn over the window. The device
draws one file per frame, so it needs no sprite positions; only the sign
rectangles are shared with SakuraHomeActivity.cpp, and this script checks them
against the background.

Resampling and dithering can differ between Pillow versions, so rebuilding
with another version may change every file. Built with Pillow 12.2.

All positions below are for the 480x800 set. Each Layout in SETS places the
picture on one screen size: scaled, with the header band at row header_y and
the room below it, as SakuraHomeActivity.cpp does.

Each set also has a night folder for Night mode: the room is dark with light
lines and only Sakura, the cat and the lamp stay lit. The device inverts the whole home
in Night mode, so these files hold the inverse of what the screen shows.

Usage: python3 scripts/generate_sakura_theme.py [folder ...]
Then copy themepacks/sakura/sd/themes to the root of the SD card.
With no args it writes every set; pass set folder names (e.g. 720) to write
only those, so a Pillow version change does not re-dither the other sets.
"""

import math
import sys
from pathlib import Path

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageOps

ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / "themepacks/sakura/source"
OUTPUT = ROOT / "themepacks/sakura/sd/themes/sakura"
WIDTH, HEIGHT = 480, 800
# Rows 0 to HEADER_BAND hold the header box and the room's top frame line.
HEADER_BAND = 87


class Layout:
    """Where a 480x800 position lands in one picture set.

    Lengths scale by num / den, rounded down. The header band goes to row
    header_y and the room continues from 480x800 row room_top just below it,
    so a set can leave out the top of the room. Keep in sync with ART_SETS in
    SakuraHomeActivity.cpp.
    """

    def __init__(self, width, height, num, den, header_y, room_top, folder):
        self.width, self.height, self.num, self.den = width, height, num, den
        self.header_y, self.room_top, self.folder = header_y, room_top, folder
        self.room_y = header_y + self.size(HEADER_BAND)
        if self.size(WIDTH) != width:
            raise SystemExit(f"{folder}: {WIDTH} scaled is {self.size(WIDTH)}, not {width}")

    def size(self, value):
        return value * self.num // self.den

    def y(self, value):
        """Row of a 480x800 row in the room."""
        return self.room_y + self.size(value - self.room_top)

    def box(self, box):
        x, y, w, h = box
        return self.size(x), self.y(y), self.size(w), self.size(h)

    def compose(self, image):
        """The set's gray screen from a full picture of any size."""
        full = image.resize((self.width, self.size(HEIGHT)), Image.Resampling.LANCZOS)
        screen = Image.new("L", (self.width, self.height), 255)
        screen.paste(full.crop((0, 0, self.width, self.size(HEADER_BAND))), (0, self.header_y))
        top = self.size(self.room_top)
        screen.paste(full.crop((0, top, self.width, top + self.height - self.room_y)), (0, self.room_y))
        return screen


SETS = [
    Layout(480, 800, 1, 1, 0, HEADER_BAND, ""),
    # EEGO A4, 552x768: full width, 15% larger. The bezel hides 24 rows at the
    # top; a header band at row 20 puts the header box at row 26. The room
    # starts lower to fit.
    Layout(552, 768, 23, 20, 20, 174, "552"),
    # Metalio E-Ink 4 Plus, 720x1200: the 480 set at the panel's 1.5x UI scale
    # (sp(480)=720, sp(800)=1200), drawn 1:1 so the dense 1216x684 panel shows a
    # native picture instead of an upscaled one. Full width, same layout as 480.
    # SakuraHomeActivity picks it by its physical-box width when uiScale != 1.
    Layout(720, 1200, 3, 2, 0, HEADER_BAND, "720"),
]
# Night pictures are in this folder inside each set's folder. Keep in sync
# with NIGHT_FOLDER in SakuraHomeActivity.cpp.
NIGHT_FOLDER = "night"

# Inner white area of each sign, in screen pixels: x, y, width, height.
# Keep in sync with SIGNS in src/activities/home/SakuraHomeActivity.cpp.
SIGNS = [
    (43, 206, 105, 51),   # Library, top left
    (338, 213, 106, 49),  # Continue Reading, top right
    (26, 375, 107, 50),   # Connect, middle left
    (358, 443, 106, 50),  # Plugins, middle right
    (53, 625, 99, 49),    # Reading Stats, bottom left
    (180, 653, 115, 55),  # Files, bottom center
    (328, 627, 106, 51),  # Settings, bottom right
]
SIGN_TOLERANCE = 2

# Screen rows from here down hold the button hints, which the device draws.
HINTS_TOP = 752

# Seed points inside the empty glasses lenses, in screen pixels.
LENS_SEEDS = [(211, 409), (256, 404)]

# Eye pairs in eyes.webp (source pixels): one search box per gaze direction.
EYE_BOXES = {
    "up-left": (80, 110, 450, 290),
    "up-right": (1000, 110, 1370, 290),
    "left": (80, 440, 450, 620),
    "center": (540, 440, 910, 620),
    "right": (1000, 440, 1370, 620),
    "down": (530, 760, 910, 940),
}
# Each eye is trimmed by its own outline width so the lens is the only ring.
EYE_OUTLINE = 10

# Head movement per pose: shift x, shift y (screen pixels), tilt (degrees,
# positive leans toward the left of the screen). The names match POSES and
# NO_FOCUS_POSE in SakuraHomeActivity.cpp; each file is "<pose>-<petal frame>.bmp".
POSES = {
    "center": (0, 0, 0),
    "up-left": (-2, -2, 2),
    "up-right": (2, -2, -2),
    "left": (-3, 0, 3),
    "right": (3, 0, -3),
    "down-left": (-2, 2, 2),
    "down": (0, 2, 0),
    "down-right": (2, 2, -2),
}
# Head ellipse (center, radii) and the chin pivot, in screen pixels. The bend
# fades to nothing over HEAD_FADE radii outside the ellipse. The faded edge
# must stay SIGN_MARGIN pixels clear of every sign; main() checks this.
HEAD = (238, 377, 80, 68)
HEAD_PIVOT = (236, 442)
HEAD_FADE = 0.2
SIGN_MARGIN = 6

PETAL_FRAMES = 3
# Petal area over the clear window glass, in screen pixels: x, y, width, height.
# The petals are scaled to fit and keep their aspect ratio.
PETAL_BOX = (168, 150, 126, 140)

# Night: areas that keep the day picture, as ellipses (center x, center y,
# radius x, radius y): Sakura with the cat, and the lamp with its light.
NIGHT_LIGHTS = [(250, 470, 140, 175), (372, 345, 55, 60)]
NIGHT_GLOW = 10  # Blur radius of the lit areas' edges.
# Outside the lit areas, gray PAPER and lighter turns black and INK and darker
# turns white; GAMMA darkens the grays between, which keeps dither noise low.
NIGHT_PAPER, NIGHT_INK, NIGHT_GAMMA = 225, 50, 1.6
# Rows above NIGHT_HEADER_BOTTOM, and each sign plus NIGHT_SIGN_MARGIN
# (NIGHT_SIGN_TOP above, for the rings it hangs from), always use the dark style.
NIGHT_HEADER_BOTTOM = 82
NIGHT_SIGN_MARGIN, NIGHT_SIGN_TOP = 8, 22


def load_gray(name):
    """Source image as grayscale, transparent areas white."""
    with Image.open(SOURCE / name) as source:
        image = Image.new("RGBA", source.size, "white")
        image.alpha_composite(source.convert("RGBA"))
    return image.convert("L")


def flood_bounds(image, seed, threshold=200, limit=20000):
    """Bounds (x0, y0, x1, y1) of the light region around seed."""
    pixels = image.load()
    width, height = image.size
    seen = {seed}
    stack = [seed]
    while stack:
        x, y = stack.pop()
        for nx, ny in ((x + 1, y), (x - 1, y), (x, y + 1), (x, y - 1)):
            if (nx, ny) in seen or not (0 <= nx < width and 0 <= ny < height) or pixels[nx, ny] <= threshold:
                continue
            seen.add((nx, ny))
            stack.append((nx, ny))
            if len(seen) > limit:
                raise ValueError(f"region at {seed} is not enclosed")
    xs = [p[0] for p in seen]
    ys = [p[1] for p in seen]
    return min(xs), min(ys), max(xs), max(ys)


def ink_bounds(image, box):
    crop = image.crop(box).point(lambda v: 255 if v < 100 else 0)
    x0, y0, x1, y1 = crop.getbbox()
    return box[0] + x0, box[1] + y0, box[0] + x1, box[1] + y1


def ellipse_mask(size, inset):
    mask = Image.new("L", size, 0)
    ImageDraw.Draw(mask).ellipse((inset, inset, size[0] - 1 - inset, size[1] - 1 - inset), fill=255)
    return mask


def load_eyes():
    """Left and right eye images per gaze direction, outlines included."""
    sheet = load_gray("eyes.webp")
    eyes = {}
    for name, box in EYE_BOXES.items():
        x0, y0, x1, y1 = ink_bounds(sheet, box)
        middle = (x0 + x1) // 2
        eyes[name] = [sheet.crop(ink_bounds(sheet, half)) for half in ((x0, y0, middle, y1), (middle, y0, x1, y1))]
    # Down-left and down-right: the down pupils slid sideways inside the outline.
    for name, direction in (("down-left", -1), ("down-right", 1)):
        pair = []
        for eye in eyes["down"]:
            width, height = eye.size
            pupil = Image.new("L", eye.size, 255)
            pupil.paste(eye, (0, 0), ellipse_mask(eye.size, EYE_OUTLINE + 5))
            moved = Image.new("L", eye.size, 255)
            moved.paste(pupil, (round(direction * width * 0.2), -round(height * 0.04)))
            result = eye.copy()
            result.paste(moved, (0, 0), ellipse_mask(eye.size, EYE_OUTLINE + 1))
            pair.append(result)
        eyes[name] = pair
    return eyes


def place_eyes(background, lenses, pair):
    image = background.copy()
    for (x0, y0, x1, y1), eye in zip(lenses, pair):
        size = (x1 - x0 + 1, y1 - y0 + 1)
        width, height = eye.size
        trimmed = eye.crop((EYE_OUTLINE, EYE_OUTLINE, width - EYE_OUTLINE, height - EYE_OUTLINE))
        image.paste(trimmed.resize(size, Image.Resampling.LANCZOS), (x0, y0), ellipse_mask(size, 0))
    return image


def turn_head(image, scale, dx, dy, degrees):
    """Shift and tilt the head about the chin, fading out around it."""
    if dx == 0 and dy == 0 and degrees == 0:
        return image
    sx, sy = scale
    cx, cy, rx, ry = HEAD[0] * sx, HEAD[1] * sy, HEAD[2] * sx, HEAD[3] * sy
    px, py = HEAD_PIVOT[0] * sx, HEAD_PIVOT[1] * sy
    reach = 1 + HEAD_FADE
    cos_a, sin_a = math.cos(math.radians(degrees)), math.sin(math.radians(degrees))
    source = image.load()
    out = image.copy()
    target = out.load()
    width, height = image.size
    x_range = range(max(0, int(cx - rx * reach)), min(width, int(cx + rx * reach) + 1))
    for y in range(max(0, int(cy - ry * reach)), min(height, int(cy + ry * reach) + 1)):
        for x in x_range:
            distance = math.hypot((x - cx) / rx, (y - cy) / ry)
            weight = min(1.0, max(0.0, (reach - distance) / HEAD_FADE))
            if weight == 0:
                continue
            weight = weight * weight * (3 - 2 * weight)
            rel_x, rel_y = x - px - dx * sx, y - py - dy * sy
            src_x = px + cos_a * rel_x + sin_a * rel_y
            src_y = py - sin_a * rel_x + cos_a * rel_y
            fx = x + (src_x - x) * weight
            fy = y + (src_y - y) * weight
            x0 = min(width - 2, max(0, int(fx)))
            y0 = min(height - 2, max(0, int(fy)))
            tx, ty = fx - x0, fy - y0
            value = (source[x0, y0] * (1 - tx) * (1 - ty) + source[x0 + 1, y0] * tx * (1 - ty)
                     + source[x0, y0 + 1] * (1 - tx) * ty + source[x0 + 1, y0 + 1] * tx * ty)
            target[x, y] = int(value + 0.5)
    return out


def load_petals(box_width, box_height):
    """Petal frames as (image, mask) fitted to the box; the mask covers whole petals."""
    sheet = load_gray("petals.webp")
    frame_width = sheet.width // PETAL_FRAMES
    frames = [sheet.crop((i * frame_width, 0, (i + 1) * frame_width, sheet.height)) for i in range(PETAL_FRAMES)]
    # One crop for all frames, so the petals move between frames, not the crop.
    boxes = [frame.point(lambda v: 255 if v < 200 else 0).getbbox() for frame in frames]
    margin = 8
    crop = (min(b[0] for b in boxes) - margin, min(b[1] for b in boxes) - margin,
            max(b[2] for b in boxes) + margin, max(b[3] for b in boxes) + margin)
    scale = min(box_width / (crop[2] - crop[0]), box_height / (crop[3] - crop[1]))
    size = (round((crop[2] - crop[0]) * scale), round((crop[3] - crop[1]) * scale))
    result = []
    for frame in frames:
        frame = frame.crop(crop).resize(size, Image.Resampling.LANCZOS)
        # Petal = everything not reachable from the border through near-white.
        outside = frame.point(lambda v: 255 if v >= 235 else 0)
        ImageDraw.floodfill(outside, (0, 0), 128)
        mask = outside.point(lambda v: 0 if v == 128 else 255)
        # White petals with a 1-pixel black edge, so they stay readable over the art.
        edge = ImageChops.subtract(mask, mask.filter(ImageFilter.MinFilter(3)))
        petal = Image.new("L", size, 255)
        petal.paste(0, (0, 0), edge)
        result.append((petal, mask))
    return result


def night_tone(screen, layout):
    """Night version of a gray screen: dark room, lit Sakura, cat and lamp."""
    width, height = screen.size
    lut = [round(255 * max(0.0, min(1.0, (NIGHT_PAPER - v) / (NIGHT_PAPER - NIGHT_INK))) ** NIGHT_GAMMA)
           for v in range(256)]
    dark = screen.point(lut)
    lit = Image.new("L", (width, height), 0)
    draw = ImageDraw.Draw(lit)
    for x, y, rx, ry in NIGHT_LIGHTS:
        x, y, rx, ry = layout.size(x), layout.y(y), layout.size(rx), layout.size(ry)
        draw.ellipse((x - rx, y - ry, x + rx, y + ry), fill=255)
    lit = lit.filter(ImageFilter.GaussianBlur(layout.size(NIGHT_GLOW)))
    frames = Image.new("L", (width, height), 255)
    draw = ImageDraw.Draw(frames)
    draw.rectangle((0, 0, width, layout.header_y + layout.size(NIGHT_HEADER_BOTTOM)), fill=0)
    for x, y, w, h in SIGNS:
        m, top = NIGHT_SIGN_MARGIN, NIGHT_SIGN_TOP
        draw.rectangle((layout.size(x - m), layout.y(y - top), layout.size(x + w + m), layout.y(y + h + m)), fill=0)
    lit = ImageChops.multiply(lit, frames.filter(ImageFilter.GaussianBlur(4)))
    return Image.composite(screen, dark, lit)


def check_head_clear_of_signs():
    cx, cy, rx, ry = HEAD
    reach = 1 + HEAD_FADE
    for i, (x, y, w, h) in enumerate(SIGNS):
        # Nearest point of the sign (with its frame) to the head center.
        nx = min(max(cx, x - SIGN_MARGIN), x + w + SIGN_MARGIN)
        ny = min(max(cy, y - SIGN_MARGIN), y + h + SIGN_MARGIN)
        if math.hypot((nx - cx) / rx, (ny - cy) / ry) < reach:
            raise SystemExit(f"head movement reaches sign {i}; shrink HEAD or HEAD_FADE")


def check_signs(screen, layout):
    for i, sign in enumerate(SIGNS):
        if sign[1] - NIGHT_SIGN_TOP < layout.room_top or layout.y(sign[1] + sign[3]) + SIGN_MARGIN > layout.height:
            raise SystemExit(f"sign {i} does not fit in the {layout.folder or 'main'} set")
        x, y, w, h = layout.box(sign)
        found = flood_bounds(screen, (x + w // 2, y + h // 2))
        expected = (x, y, x + w - 1, y + h - 1)
        if any(abs(a - b) > SIGN_TOLERANCE for a, b in zip(found, expected)):
            fx0, fy0, fx1, fy1 = found
            raise SystemExit(f"sign {i} is at {(fx0, fy0, fx1 - fx0 + 1, fy1 - fy0 + 1)}; "
                             "update SIGNS here and in SakuraHomeActivity.cpp")


def main():
    only = set(sys.argv[1:])  # set folder names to emit; empty means every set
    background = load_gray("background.webp")
    if abs(background.width * HEIGHT - background.height * WIDTH) > background.width * 4:
        raise SystemExit(f"background must be {WIDTH}:{HEIGHT}, got {background.size}")
    scale = (background.width / WIDTH, background.height / HEIGHT)
    lenses = [flood_bounds(background, (round(x * scale[0]), round(y * scale[1])), limit=40000)
              for x, y in LENS_SEEDS]
    check_head_clear_of_signs()

    eyes = load_eyes()
    heads = {pose: turn_head(place_eyes(background, lenses, eyes[pose]), scale, *POSES[pose]) for pose in POSES}
    for layout in SETS:
        if only and layout.folder not in only:
            continue
        write_set(heads, layout, OUTPUT / layout.folder, night=False)
        write_set(heads, layout, OUTPUT / layout.folder / NIGHT_FOLDER, night=True)


def write_set(heads, layout, output, night):
    width, height = layout.width, layout.height
    check_signs(layout.compose(heads["center"]), layout)
    petal_x, petal_y, petal_width, petal_height = layout.box(PETAL_BOX)
    petals = load_petals(petal_width, petal_height)
    if petal_y < layout.room_y:  # Keep petals out of the header band.
        for _, mask in petals:
            ImageDraw.Draw(mask).rectangle((0, 0, mask.width, layout.room_y - petal_y - 1), fill=0)

    def dithered(pose):
        screen = layout.compose(heads[pose])
        if night:
            screen = night_tone(screen, layout)
        if layout.y(HINTS_TOP) < height:
            screen.paste(0 if night else 255, (0, layout.y(HINTS_TOP), width, height))
        return screen.convert("1", dither=Image.Dither.FLOYDSTEINBERG)

    # Dithering spreads every change down and right, so each pose keeps the
    # center pose's pixels outside the head; only the head and petals change
    # between pictures, which keeps the rest of the screen from flickering.
    base = dithered("center")
    cx, cy, rx, ry = layout.size(HEAD[0]), layout.y(HEAD[1]), layout.size(HEAD[2]), layout.size(HEAD[3])
    reach = 1 + HEAD_FADE
    head_mask = Image.new("1", (width, height), 0)
    ImageDraw.Draw(head_mask).ellipse((cx - rx * reach - 1, cy - ry * reach - 1,
                                       cx + rx * reach + 1, cy + ry * reach + 1), fill=1)
    output.mkdir(parents=True, exist_ok=True)
    for pose in POSES:
        screen = base.copy()
        screen.paste(dithered(pose), (0, 0), head_mask)
        for frame, (petal, mask) in enumerate(petals):
            image = screen.copy()
            image.paste(petal.convert("1"), (petal_x, petal_y), mask)
            if night:
                image = ImageOps.invert(image.convert("L")).convert("1", dither=Image.Dither.NONE)
            image.save(output / f"{pose}-{frame}.bmp")
    print(f"Wrote {len(POSES) * PETAL_FRAMES} {width}x{height} images to {output.relative_to(ROOT)}")

if __name__ == "__main__":
    main()
