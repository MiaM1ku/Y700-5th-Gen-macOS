# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bake the Y700 dual-boot picker into one background and small state overlays.

Themes:
  - legion      : Default Legion poster light-glass theme (upstream layout).
  - nebula-dark : Procedural Apple-style Liquid Nebula Glass dark theme with
                  centered symmetrical dual-OS cards and slot-agnostic labels.
"""

import argparse
from functools import lru_cache
from pathlib import Path

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont, ImageOps


SRC = Path(__file__).resolve().parent
MEDIUM_FONT = Path("C:/Windows/Fonts/Noto Sans SC Medium (TrueType).otf")
BOLD_FONT = Path("C:/Windows/Fonts/Noto Sans SC Bold (TrueType).otf")
SIZE = (3040, 1904)
INK = "#17183e"
MUTED = "#464770"
WHITE = (255, 255, 255)
VIOLET = (89, 76, 242)
CARDS = [(150, 594, 516, 512), (730, 594, 516, 512)]
POWER = (150, 1214, 436, 138)
STATUS = (636, 1214, 610, 138)
TRACK = (648, 1312, 586, 14)
RAIL_COLOR = "#c1badc"
PADDING = 30

# Liquid Nebula Glass centered symmetrical layout (3040x1904, center_x = 1520).
# Every banner tile is 680x124x3 = 252,960 B <= ASSET_POOL_BYTES - tip_bytes (261,850 B).
NEBULA_CARDS = [(840, 540, 620, 620), (1580, 540, 620, 620)]
NEBULA_POWER = (1330, 1436, 380, 102)
NEBULA_STATUS = (1180, 1252, 680, 124)
NEBULA_TRACK = (1220, 1348, 600, 14)
NEBULA_CARD_PAD = 44
NEBULA_POWER_PAD = 34
NEBULA_RAIL_RGB = (40, 48, 68)
NEBULA_FILL_RGB = (228, 238, 255)


@lru_cache(None)
def font(size, bold=False):
    return ImageFont.truetype(str(BOLD_FONT if bold else MEDIUM_FONT), size)


def label(canvas, position, text, size, color=INK, bold=False, left=False, right=False):
    """Align by actual ink bounds, independent of the CJK font's line box."""
    x, y = position
    face = font(size, bold)
    l, t, r, b = face.getbbox(text)
    if left:
        x -= l
    elif right:
        x -= r
    else:
        x -= (l + r) // 2
    y -= (t + b) // 2
    ImageDraw.Draw(canvas).text((x, y), text, font=face, fill=color)


def pixels(values):
    return Image.fromarray(np.clip(values + 0.5, 0, 255).astype(np.uint8))


def mix(original, color, amount):
    alpha = np.clip(np.asarray(amount, np.float32), 0, 1)[..., None]
    return original + (np.asarray(color, np.float32) - original) * alpha


def smooth(start, end, value):
    a = np.clip((value - start) / (end - start), 0, 1)
    return a * a * (3 - 2 * a)


def grid(w, h):
    return np.arange(w, dtype=np.float32)[None, :] + 0.5, np.arange(h, dtype=np.float32)[:, None] + 0.5


def distance(x, y, width, height, radius):
    dx = np.abs(x - width / 2) - (width / 2 - radius)
    dy = np.abs(y - height / 2) - (height / 2 - radius)
    return np.hypot(np.maximum(dx, 0), np.maximum(dy, 0)) + np.minimum(np.maximum(dx, dy), 0) - radius


def overlay_icon(canvas, icon, center, size, shadow_color, shadow_alpha=0.3, shadow_dy=13):
    icon = icon.resize((size, size), Image.Resampling.LANCZOS)
    x, y = center[0] - size // 2, center[1] - size // 2
    shadow = Image.new("L", (size + 80, size + 80))
    shadow.paste(icon.getchannel("A"), (40, 40 + shadow_dy))
    shadow = shadow.filter(ImageFilter.GaussianBlur(14)).point(lambda v: int(v * shadow_alpha))
    canvas.paste(shadow_color, (x - 40, y - 40, x + size + 40, y + size + 40), shadow)
    canvas.paste(icon, (x, y), icon)


def android_icon():
    """Green Android head lit from above, with recessed eyes and rounded antennae."""
    x, y = grid(640, 640)
    u = (x - 320) / 300
    v = (y - 512) / 301
    depth = np.sqrt(np.maximum(0, 1 - u**2 - v**2))
    ax = np.abs(x - 320) - 154
    ay = y - 252
    t = np.clip((ax * 68 - ay * 125) / (68**2 + 125**2), 0, 1)
    rod = np.hypot(ax - t * 68, ay + t * 125)
    metal = mix(np.array([0, 133, 94], np.float32), [105, 253, 151], smooth(18, 2, rod))
    metal = mix(metal, [187, 255, 207], np.exp(-((ax - t * 68 + np.sign(u) * 6) / 6)**2) * 0.57)
    head = mix(np.array([2, 144, 100], np.float32), [54, 226, 118],
               np.clip(-0.26 * u - 0.48 * v + 0.72 * depth, 0, 1))
    head = mix(head, [183, 255, 162], np.exp(-((u + 0.34)**2 + (v + 0.71)**2) * 5) * 0.79)
    head = mix(head, [0, 116, 106], smooth(-0.12, 0, v) * 0.42)
    head = mix(head, [133, 255, 230], (1 - depth)**3 * 0.67)
    eye = np.hypot((np.abs(u) - 0.45) / 0.082, (v + 0.34) / 0.104)
    head = mix(head, [7, 91, 83], np.exp(-((eye - 1) / 0.11)**2) * 0.52)
    head = mix(head, [12, 30, 47], smooth(1, 0.95, eye))
    head = mix(head, [51, 65, 80], smooth(0.96, 0.47, eye) * smooth(-0.34, -0.43, v))
    silhouette = np.maximum(np.hypot(u, v) - 1, v)
    cap = smooth(0.002, -0.002, silhouette)
    icon = pixels(mix(metal, head, cap))
    icon.putalpha(pixels(255 * np.maximum(cap, smooth(20, 18, rod))))
    return icon


def finder_icon():
    """Split-tone Finder face with a curved profile and gloss on the upper edge."""
    x, y = grid(640, 640)
    u, v = x / 640, y / 640
    outline = (np.abs(u * 2 - 1)**4.5 + np.abs(v * 2 - 1)**4.5)**(1 / 4.5)
    blue = mix(np.array([70, 219, 255], np.float32), [22, 87, 246], smooth(0, 0.93, v))
    blue = mix(blue, [156, 246, 255], np.exp(-((u - 0.26)**2 + (v - 0.08)**2) / 0.046) * 0.58)
    ice = mix(np.array([252, 255, 255], np.float32), [178, 220, 255], v**1.8)
    profile = np.where(v < 0.55, 0.417 + (v - 0.55)**2 * 0.49, 0.535 + (v - 0.63)**2 * 0.36)
    face = mix(blue, ice, smooth(-0.003, 0.003, u - profile))
    face = mix(face, [16, 65, 191], smooth(0.92, 1, outline) * 0.24 * v)
    face = mix(face, WHITE, smooth(0.966, 1, outline) * 0.75)
    icon = pixels(face)
    draw = ImageDraw.Draw(icon)
    for cx in [165, 474]:
        draw.rounded_rectangle((cx - 16, 148, cx + 16, 255), radius=16, fill="#112150")
    for i in range(-192, 193):
        cx, cy = 320 + i, round(473 - 71 * (i / 192)**2)
        draw.ellipse((cx - 14, cy - 14, cx + 14, cy + 14), fill="#112150")
    icon.putalpha(pixels(255 * smooth(0.996, 0.991, outline)))
    return icon


def power_symbol(size, color):
    symbol = Image.new("RGBA", (160, 160))
    pen = ImageDraw.Draw(symbol)
    pen.arc((11, 17, 149, 155), -60, 240, fill=color, width=16)
    pen.rounded_rectangle((72, 3, 88, 82), 8, fill=color)
    return symbol.resize((size, size), Image.Resampling.LANCZOS)


# ===================== Theme 1: Default Legion Light Glass =====================

def wallpaper_legion():
    original = Image.open(SRC.parent / "wallpaper.jpg").convert("RGB")
    if original.size != (1536, 1024):
        raise ValueError("The artwork mask is specific to the supplied 1536 x 1024 Legion poster.")
    photo = np.asarray(original, np.float32)
    x, y = grid(*original.size)

    mask = Image.new("L", original.size)
    ImageDraw.Draw(mask).polygon([
        (0, 0), (747, 0), (745, 176), (729, 245), (762, 278), (773, 356),
        (723, 377), (693, 401), (657, 436), (603, 457), (587, 526),
        (574, 557), (650, 582), (675, 652), (674, 719), (629, 747), (0, 726),
    ], fill=255)
    cutout = np.asarray(mask.filter(ImageFilter.GaussianBlur(9)), np.float32) / 255
    print_area = (x > 620) & (x < 785) & (y > 269) & (y < 396)
    ink = print_area & (photo[..., 2] - photo[..., 1] > 48)
    ink |= (x > 610) & (x < 710) & (y > 379) & (y < 394)
    ink_mask = pixels(ink * 255).filter(ImageFilter.MaxFilter(13)).filter(ImageFilter.GaussianBlur(1.75))
    cutout = np.maximum(cutout, np.asarray(ink_mask, np.float32) / 255)
    field = mix(np.array([191, 197, 249], np.float32), [239, 238, 255], smooth(0, 250, y))
    field = mix(field, [255, 221, 247], np.exp(-((x - 497) / 245)**2 - ((y - 204) / 190)**2))
    field = mix(field, [133, 205, 255], np.exp(-((x - 42) / 305)**2 - ((y - 450) / 172)**2))
    field = mix(field, [181, 158, 248], np.exp(-((x - 301) / 270)**2 - ((y - 555) / 156)**2))
    wave = y - (419 - 119 * np.cos(x / 148 + 1.25))
    field = mix(field, [117, 106, 251], smooth(-2, 3, wave) * np.exp(-np.abs(wave) / 83) * 0.82)
    field = mix(field, WHITE, np.exp(-(wave / 2)**2) * 0.83)
    wave = y - (407 + 115 * np.cos(x / 132 + 0.09))
    field = mix(field, [243, 150, 248], smooth(-4, 2, wave) * np.exp(-np.abs(wave) / 123) * 0.74)
    field = mix(field, WHITE, np.exp(-(wave / 3)**2) * 0.78)
    wave = y - (471 + 76 * np.cos(x / 175 + 1.55))
    field = mix(field, [186, 216, 255], smooth(-1, 3, wave) * np.exp(-np.abs(wave) / 75) * 0.78)
    field = mix(field, WHITE, np.exp(-(wave / 1.2)**2) * 0.72)
    field = mix(field, [242, 234, 253], smooth(567, 724, y))
    field = mix(field, [244, 241, 251], smooth(558, 705, x))
    cutout *= 1 - smooth(503, 735, x) * smooth(195, 108, y)
    photo = mix(photo, field, cutout)

    desk = np.asarray(pixels(photo).filter(ImageFilter.GaussianBlur(30)), np.float32)
    bottom = smooth(818, 878, y) * np.maximum(smooth(492, 440, x), smooth(1105, 1155, x))
    photo = mix(photo, desk, bottom)
    photo = mix(photo, (23, 18, 64), smooth(745, 978, y) * 0.8)
    image = ImageOps.fit(pixels(photo), SIZE, Image.Resampling.LANCZOS, centering=(0.5, 0))

    tag = original.crop((48, 42, 226, 101)).resize((240, 80), Image.Resampling.LANCZOS)
    image.paste(tag, (150, 111))
    word = original.crop((249, 44, 484, 100)).convert("L")
    alpha = word.point(lambda v: (v - 180) * 255 / 62).resize((317, 76), Image.Resampling.LANCZOS)
    image.paste(INK, (419, 111, 736, 187), alpha)
    return image


def glass_legion(canvas, rect, radius, selected=False, accent=VIOLET):
    left, top, w, h = rect
    pad = PADDING
    box = (left - pad, top - pad, left + w + pad, top + h + pad)
    crop = canvas.crop(box)
    x, y = grid(*crop.size)
    x, y = x - pad, y - pad
    edge = distance(x, y, w, h, radius)
    normal_y, normal_x = np.gradient(edge)
    under = np.asarray(crop, np.float32)
    shadow = distance(x, y - 10, w, h, radius)
    outside = mix(under, (41, 25, 111), 0.2 * smooth(20, -9, shadow))
    if selected:
        outside = mix(outside, accent, 0.36 * smooth(pad, 0, edge))
        outside = mix(outside, WHITE, smooth(11, 9, edge))
        outside = mix(outside, accent, smooth(8, 6, edge))

    inside = np.maximum(-edge, 0)
    bevel = min(28, radius * 0.32)
    bend = np.exp(-inside / bevel) * np.cos(inside / bevel * 1.6)
    lens_x = np.clip(x + pad - normal_x * bend * 92, 0, crop.width - 1).astype(int)
    lens_y = np.clip(y + pad - normal_y * bend * 92, 0, crop.height - 1).astype(int)
    sharp = np.asarray(crop.filter(ImageFilter.GaussianBlur(2)), np.float32)
    soft = np.asarray(crop.filter(ImageFilter.GaussianBlur(14)), np.float32)
    pane = mix(soft[lens_y, lens_x], sharp[lens_y, lens_x], np.exp(-inside / 20))
    pane = mix(pane, WHITE, 0.21 + 0.18 * (1 - y / h)**2 + 0.09 * selected)
    pane = mix(pane, accent, 0.04 * selected)
    light = (-normal_x * 0.55 - normal_y * 0.84)
    pane = mix(pane, (81, 68, 166), np.exp(-(inside / 11)**2) * (0.26 - 0.09 * light))
    pane = mix(pane, WHITE, np.exp(-((inside - 11) / 6)**2) * (0.22 + 0.27 * light))
    pane = mix(pane, WHITE, np.exp(-inside / 2.1) * (0.76 + 0.5 * light**2))
    pane = mix(pane, WHITE, smooth(5, 1.5, inside) * (0.75 + light * 0.24))
    pane = mix(pane, WHITE, np.exp(-((x / w + 0.54 * y / h - 0.19) / 0.26)**2) * 0.3)
    specular = np.exp(-((inside - 7) / 4.2)**2) * (0.6 + 0.4 * np.cos(8 * (x / w - y / h)))
    pane = mix(pane, WHITE, specular * 0.61)
    result = mix(outside, pane, smooth(0.65, -0.65, edge))
    canvas.paste(pixels(result), box[:2])


def draw_check(canvas, cx, cy):
    mark = Image.new("RGBA", (240, 240))
    pen = ImageDraw.Draw(mark)
    pen.ellipse((3, 3, 236, 236), fill="#6155ef", outline="#ffffff", width=9)
    points = [(63, 120), (104, 161), (177, 82)]
    pen.line(points, fill="white", width=24, joint="curve")
    for x, y in points:
        pen.ellipse((x - 12, y - 12, x + 12, y + 12), fill="white")
    mark = mark.resize((70, 70), Image.Resampling.LANCZOS)
    canvas.paste(mark, (cx - 35, cy - 35), mark)


def draw_card_legion(canvas, index, icon, selected):
    x, y, w, h = CARDS[index]
    middle = x + w // 2
    glass_legion(canvas, CARDS[index], radius=108, selected=selected)
    if index == 0:
        overlay_icon(canvas, icon, (middle, y + 182), 298, "#126354")
        name, details = "Android", "安卓系统   ·   Slot A"
    else:
        overlay_icon(canvas, icon, (middle, y + 182), 208, "#183c9d")
        name, details = "macOS", "版本 27.3   ·   Slot B"
    label(canvas, (middle, y + 348), name, 78, bold=True)
    label(canvas, (middle, y + 434), details, 36, MUTED)
    if selected:
        draw_check(canvas, x + w - 69, y + 69)


def draw_power_legion(canvas, selected):
    x, y, w, h = POWER
    glass_legion(canvas, POWER, radius=h // 2, selected=selected, accent=(225, 45, 88))
    color = "#bc1b43" if selected else INK
    icon = power_symbol(51, color)
    canvas.paste(icon, (x + 50, y + 42), icon)
    label(canvas, (x + 127, y + 68), "关机", 43, color, left=True)
    label(canvas, (x + 237, y + 71), "Shut Down", 30, color, left=True)


def controls_legion(canvas):
    legend = [
        (655, "音量键切换", "Volume ± to switch"),
        (1412, "电源键确认", "Power to confirm"),
        (2118, "双音量键翻转并保存", "Both volume keys to flip & save"),
    ]
    for i, (x, title, sub) in enumerate(legend):
        label(canvas, (x, 1730), title, 39, "white", left=True)
        label(canvas, (x, 1791), sub, 31, "#e1e1ff", left=True)
        key = Image.new("RGBA", (328, 328))
        draw = ImageDraw.Draw(key)
        draw.rounded_rectangle((5, 5, 322, 322), 97, fill=(255, 255, 255, 28),
                               outline=(255, 255, 255, 190), width=9)
        if i == 1:
            key.alpha_composite(power_symbol(176, "white"), (76, 76))
        elif i == 0:
            for y in (111, 218):
                draw.rounded_rectangle((91, y - 10, 237, y + 10), 10, fill="white")
            draw.rounded_rectangle((154, 38, 174, 184), 10, fill="white")
        else:
            draw.arc((77, 75, 251, 249), -104, 188, fill="white", width=20)
            draw.polygon([(51, 119), (131, 145), (74, 203)], fill="white")
        key = key.resize((95, 95), Image.Resampling.LANCZOS)
        canvas.paste(key, (x - 132, 1712), key)


# ===================== Theme 2: Liquid Nebula Glass (Centered Dark) =====================

def wallpaper_nebula():
    """Procedural deep-space Liquid Nebula Glass canvas (zero external assets)."""
    w, h = SIZE
    x, y = grid(w, h)
    u = x / w
    v = y / h

    # Deep Space Black obsidian foundation (calibrated for P3 wide-gamut LCD)
    field = mix(np.full((h, w, 3), [10, 12, 19], np.float32), [5, 6, 10], smooth(0.0, 1.0, v))
    # Subtle zenith cool atmospheric sheen
    field = mix(field, [24, 31, 48], np.exp(-((u - 0.50) / 0.44)**2 - ((v + 0.08) / 0.34)**2) * 0.45)
    # Left deep emerald-teal mist (restrained harmony behind Android card)
    field = mix(field, [18, 72, 86], np.exp(-((u - 0.25) / 0.28)**2 - ((v - 0.39) / 0.30)**2) * 0.34)
    field = mix(field, [24, 100, 98], np.exp(-((u - 0.32) / 0.17)**2 - ((v - 0.48) / 0.20)**2) * 0.14)
    # Right midnight sapphire-slate mist (restrained, zero neon cobalt glare on P3)
    field = mix(field, [38, 52, 118], np.exp(-((u - 0.74) / 0.28)**2 - ((v - 0.39) / 0.30)**2) * 0.34)
    field = mix(field, [62, 54, 132], np.exp(-((u - 0.68) / 0.18)**2 - ((v - 0.28) / 0.22)**2) * 0.15)
    # Subtle lower horizon slate mist
    field = mix(field, [26, 33, 56], np.exp(-((u - 0.50) / 0.48)**2 - ((v - 0.92) / 0.28)**2) * 0.28)

    # Silky translucent liquid-glass light waves sweeping softly behind cards
    wave1 = (v - (0.44 - 0.09 * np.cos(u * 4.2 + 0.6))) * h
    field = mix(field, [56, 98, 162], smooth(-8, 14, wave1) * np.exp(-np.abs(wave1) / 145.0) * 0.15)
    field = mix(field, [180, 210, 248], np.exp(-(wave1 / 12.0)**2) * 0.075)

    wave2 = (v - (0.56 + 0.08 * np.cos(u * 3.6 - 0.4))) * h
    field = mix(field, [86, 72, 168], smooth(-12, 10, wave2) * np.exp(-np.abs(wave2) / 170.0) * 0.12)
    field = mix(field, [205, 216, 248], np.exp(-(wave2 / 14.0)**2) * 0.05)

    # Soft vignette focusing attention on the centered dual-OS stage
    vignette = np.hypot((u - 0.5) * 1.45, (v - 0.48) * 1.35)
    field = mix(field, [3, 4, 7], smooth(0.56, 1.25, vignette) * 0.58)

    # Deterministic micro-dither (+/-0.45 LSB) to prevent 8-bit banding on 3K panel
    rng = np.random.default_rng(20270101)
    field += rng.uniform(-0.45, 0.45, field.shape).astype(np.float32)

    image = pixels(field)

    # Minimal top bar (slot-agnostic & SKU-agnostic)
    label(image, (132, 92), "LEGION Y700", 34, "#cdd6ea", bold=True, left=True)
    label(image, (382, 92), "·   TB323FU", 32, "#75809c", left=True)
    label(image, (2908, 92), "UEFI   ·   DUAL BOOT", 30, "#75809c", right=True)

    # Centered Apple-style headline
    label(image, (1520, 326), "选择启动系统", 86, "#f4f7ff", bold=True)
    label(image, (1520, 424), "S T A R T U P   O P T I O N S", 30, "#838eab")

    # Subtle bottom separator line
    draw = ImageDraw.Draw(image)
    draw.rectangle((132, 1648, 2908, 1650), fill="#1a2030")
    controls_nebula(image)
    return image


def glass_nebula(canvas, rect, radius, pad, selected=False, accent=(106, 168, 255)):
    """Dark liquid-glass frosted panel with specular rim and feathered ambient aura."""
    left, top, w, h = rect
    box = (left - pad, top - pad, left + w + pad, top + h + pad)
    crop = canvas.crop(box)
    x, y = grid(*crop.size)
    x, y = x - pad, y - pad
    edge = distance(x, y, w, h, radius)
    normal_y, normal_x = np.gradient(edge)
    under = np.asarray(crop, np.float32)

    # Soft drop shadow + feathered ambient glow (decays cleanly to 0 before pad edge)
    shadow = distance(x, y - 10, w, h, radius)
    outside = mix(under, (2, 3, 5), (0.56 if selected else 0.36) * (smooth(pad - 2, -4, shadow) ** 1.4))
    if selected:
        outside = mix(outside, accent, 0.24 * (smooth(pad - 2, 0, edge) ** 1.7))
        outside = mix(outside, (218, 232, 255), 0.50 * smooth(4.2, 0.5, edge))

    inside = np.maximum(-edge, 0)
    bevel = min(24, radius * 0.28)
    bend = np.exp(-inside / bevel) * np.cos(inside / bevel * 1.55)
    lens_x = np.clip(x + pad - normal_x * bend * 44, 0, crop.width - 1).astype(int)
    lens_y = np.clip(y + pad - normal_y * bend * 44, 0, crop.height - 1).astype(int)

    sharp = np.asarray(crop.filter(ImageFilter.GaussianBlur(3)), np.float32)
    soft = np.asarray(crop.filter(ImageFilter.GaussianBlur(22)), np.float32)
    pane = mix(soft[lens_y, lens_x], sharp[lens_y, lens_x], np.exp(-inside / 18) * 0.45)

    # Smoked obsidian-glass tint: crisp dark contrast for wide-gamut displays
    if selected:
        pane = mix(pane, (18, 23, 35), 0.50)
        pane = mix(pane, WHITE, 0.065 + 0.075 * (1 - y / h)**2)
        pane = mix(pane, accent, 0.075 * np.exp(-((x / w - 0.5)**2 / 0.35 + (y / h - 0.24)**2 / 0.28)))
    else:
        pane = mix(pane, (10, 13, 20), 0.66)
        pane = mix(pane, WHITE, 0.02 + 0.025 * (1 - y / h)**2)

    # Subtle top-left directional specular rim highlight (Apple glass signature)
    light = np.clip(-normal_x * 0.45 - normal_y * 0.89, -1, 1)
    rim_alpha = (0.46 + 0.30 * np.maximum(light, 0)) if selected else (0.14 + 0.10 * np.maximum(light, 0))
    pane = mix(pane, (238, 245, 255), smooth(3.6, 0.8, inside) * rim_alpha)
    if selected:
        pane = mix(pane, accent, np.exp(-((inside - 5.5) / 3.5)**2) * 0.18)
        pane = mix(pane, WHITE, np.exp(-((x / w + 0.62 * y / h - 0.22) / 0.24)**2) * 0.065)

    result = mix(outside, pane, smooth(0.75, -0.75, edge))
    canvas.paste(pixels(result), box[:2])


def draw_icon_well(canvas, center, size, radius, top_rgb, bot_rgb, rim_rgb, active):
    cx, cy = center
    x0, y0 = cx - size // 2, cy - size // 2
    box = (x0, y0, x0 + size, y0 + size)
    crop = np.asarray(canvas.crop(box), np.float32)
    gx, gy = grid(size, size)
    edge = distance(gx, gy, size, size, radius)
    inside = np.maximum(-edge, 0)
    ny, nx = np.gradient(edge)
    v = gy / size
    well = mix(np.full((size, size, 3), top_rgb, np.float32), bot_rgb, smooth(0.0, 1.0, v))
    if not active:
        well = mix(well, (16, 19, 28), 0.42)
    light = np.clip(-nx * 0.4 - ny * 0.9, 0, 1)
    well = mix(well, rim_rgb, smooth(3.2, 0.6, inside) * (0.42 + 0.35 * light if active else 0.16))
    out = mix(crop, well, smooth(0.75, -0.75, edge))
    canvas.paste(pixels(out), (x0, y0))


def draw_card_nebula(canvas, index, icon, selected):
    x, y, w, h = NEBULA_CARDS[index]
    middle = x + w // 2
    accent = (56, 214, 138) if index == 0 else (98, 166, 255)
    glass_nebula(canvas, NEBULA_CARDS[index], radius=84, pad=NEBULA_CARD_PAD,
                 selected=selected, accent=accent)

    if index == 0:
        draw_icon_well(canvas, (middle, y + 194), 226, 56,
                       (24, 58, 44), (13, 30, 24), (120, 240, 178), selected)
        icon_img = icon if selected else Image.blend(
            icon, Image.new("RGBA", icon.size, (18, 24, 34, 255)), 0.28)
        icon_img.putalpha(icon.getchannel("A"))
        overlay_icon(canvas, icon_img, (middle, y + 190), 168, "#061c14",
                     shadow_alpha=0.45 if selected else 0.22, shadow_dy=10)
        name, details = "Android", "安卓系统"
    else:
        draw_icon_well(canvas, (middle, y + 194), 226, 56,
                       (28, 48, 86), (15, 25, 46), (156, 206, 255), selected)
        icon_img = icon if selected else Image.blend(
            icon, Image.new("RGBA", icon.size, (18, 24, 34, 255)), 0.28)
        icon_img.putalpha(icon.getchannel("A"))
        overlay_icon(canvas, icon_img, (middle, y + 194), 144, "#081430",
                     shadow_alpha=0.48 if selected else 0.22, shadow_dy=10)
        name, details = "macOS", "macOS 27.3"

    label(canvas, (middle, y + 368), name, 66, "#ffffff" if selected else "#98a2ba", bold=True)
    label(canvas, (middle, y + 440), details, 33, "#a8b4ce" if selected else "#616b85")

    # Apple Startup Options pill ("继续  →")
    pw, ph = 204, 62
    px, py = middle - pw // 2, y + 506
    draw = ImageDraw.Draw(canvas)
    if selected:
        draw.rounded_rectangle((px, py, px + pw, py + ph), radius=ph // 2, fill="#f2f6ff")
        label(canvas, (middle, py + ph // 2), "继续   →", 30, "#0b0e16", bold=True)
    else:
        draw.rounded_rectangle((px, py, px + pw, py + ph), radius=ph // 2,
                               fill="#161b28", outline="#2a3246", width=2)
        label(canvas, (middle, py + ph // 2), "继续   →", 29, "#5e6882")


def draw_power_nebula(canvas, selected):
    x, y, w, h = NEBULA_POWER
    glass_nebula(canvas, NEBULA_POWER, radius=h // 2, pad=NEBULA_POWER_PAD,
                 selected=selected, accent=(235, 76, 114))
    color = "#ff7896" if selected else "#8f9ab4"
    text_color = "#ffffff" if selected else "#9aa5bf"
    icon = power_symbol(42, color)
    canvas.paste(icon, (x + 48, y + (h - 42) // 2), icon)
    label(canvas, (x + 114, y + h // 2 - 1), "关机", 36, text_color, bold=selected, left=True)
    label(canvas, (x + 204, y + h // 2 + 1), "Shut Down", 26, "#d2dae9" if selected else "#69738c", left=True)


def controls_nebula(canvas):
    legend = [
        (702, "音量键切换", "Volume ± to switch"),
        (1392, "电源键确认", "Power to confirm"),
        (2062, "双音量键翻转并保存", "Both volume keys to flip & save"),
    ]
    for i, (x, title, sub) in enumerate(legend):
        label(canvas, (x, 1736), title, 34, "#cfd7ea", left=True)
        label(canvas, (x, 1788), sub, 26, "#6f7a96", left=True)
        key = Image.new("RGBA", (320, 320))
        draw = ImageDraw.Draw(key)
        draw.rounded_rectangle((8, 8, 311, 311), 92, fill=(255, 255, 255, 16),
                               outline=(255, 255, 255, 88), width=8)
        if i == 1:
            key.alpha_composite(power_symbol(156, "#cfd7ea"), (82, 82))
        elif i == 0:
            for y in (110, 212):
                draw.rounded_rectangle((94, y - 9, 226, y + 9), 9, fill="#cfd7ea")
            draw.rounded_rectangle((151, 44, 169, 176), 9, fill="#cfd7ea")
        else:
            draw.arc((78, 78, 242, 242), -104, 188, fill="#cfd7ea", width=18)
            draw.polygon([(54, 120), (130, 144), (76, 198)], fill="#cfd7ea")
        key = key.resize((82, 82), Image.Resampling.LANCZOS)
        canvas.paste(key, (x - 114, 1720), key)


MESSAGES = [
    ("PAUSED", "倒计时已暂停", "Countdown paused"),
    ("FLIPPED", "已翻转并保存", "Screen flipped and saved"),
    ("RESTORED", "已恢复方向并保存", "Orientation restored and saved"),
    ("FLIP_FAILED", "已翻转，保存失败", "Screen flipped, save failed"),
    ("ANDROID", "正在重启至 Android…", "Rebooting to Android…"),
    ("OFF", "正在关机…", "Shutting down…"),
    ("MACOS", "正在启动 macOS…", "Starting macOS…"),
    ("USB_ON", "正在启动 macOS…", "Starting macOS • USB 3.0 on"),
    ("USB_READY", "正在启动 macOS…", "Starting macOS • USB 3.0 ready"),
]


def status_image(background, status_rect, track_rect, rail_color, title_color, sub_color,
                 message=None, seconds=None):
    x, y, w, h = status_rect
    result = background.crop((x, y, x + w, y + h))
    if message:
        label(result, (w // 2, int(h * 0.32)), message[1], 36, title_color, bold=True)
        label(result, (w // 2, int(h * 0.74)), message[2], 27, sub_color)
    else:
        label(result, (w // 2, int(h * 0.34)),
              f"{seconds} 秒后自动启动   ·   Auto-boot in {seconds}s", 31, title_color)
        tx, ty, tw, th = track_rect
        tx, ty = tx - x, ty - y
        ImageDraw.Draw(result).rounded_rectangle((tx, ty, tx + tw - 1, ty + th - 1), th // 2, rail_color)
    return result


def render(theme="legion", preview_dir=None):
    if theme == "nebula-dark":
        background = wallpaper_nebula()
        cards_rect = NEBULA_CARDS
        power_rect = NEBULA_POWER
        status_rect = NEBULA_STATUS
        track_rect = NEBULA_TRACK
        card_pad = NEBULA_CARD_PAD
        power_pad = NEBULA_POWER_PAD
        rail_color = NEBULA_RAIL_RGB
        fill_color = NEBULA_FILL_RGB
        title_color = "#d6dff2"
        sub_color = "#7e8aa6"
        draw_card_fn = draw_card_nebula
        draw_power_fn = draw_power_nebula
    else:
        background = wallpaper_legion()
        label(background, (150, 366), "选择启动系统", 98, bold=True, left=True)
        label(background, (152, 482), "Choose an operating system", 44, MUTED, left=True)
        controls_legion(background)
        cards_rect = CARDS
        power_rect = POWER
        status_rect = STATUS
        track_rect = TRACK
        card_pad = PADDING
        power_pad = PADDING
        rail_color = RAIL_COLOR
        fill_color = VIOLET
        title_color = INK
        sub_color = MUTED
        draw_card_fn = draw_card_legion
        draw_power_fn = draw_power_legion

    icons = [android_icon(), finder_icon()]
    highlights = []
    for item, rect in enumerate([*cards_rect, power_rect]):
        x, y, w, h = rect
        pad = card_pad if item < 2 else power_pad
        bounds = (x - pad, y - pad, x + w + pad, y + h + pad)
        active = background.copy()
        if item < 2:
            draw_card_fn(active, item, icons[item], True)
            draw_card_fn(background, item, icons[item], False)
        else:
            draw_power_fn(active, True)
            draw_power_fn(background, False)
        highlights.append((active.crop(bounds), bounds[:2]))

    banners = [
        status_image(background, status_rect, track_rect, rail_color, title_color, sub_color, message=m)
        for m in MESSAGES
    ]
    banners += [
        status_image(background, status_rect, track_rect, rail_color, title_color, sub_color, seconds=s)
        for s in range(9)
    ]

    tx, ty, tw, th = track_rect
    bar = banners[-1].crop((tx - status_rect[0], ty - status_rect[1],
                            tx - status_rect[0] + tw, ty - status_rect[1] + th))
    ImageDraw.Draw(bar).rounded_rectangle((0, 0, tw - 1, th - 1), th // 2, fill_color)
    tip = Image.new("RGB", (th, th), rail_color)
    ImageDraw.Draw(tip).ellipse((0, 0, th - 1, th - 1), fill_color)
    tip = tip.crop((th // 2, 0, th, th))

    # Sanity check: ensure each banner fits inside BaldurBootGui's 256 KiB read-ahead pool.
    tip_sz = 3 * tip.width * tip.height
    banner_sz = 3 * banners[0].width * banners[0].height
    assert banner_sz <= 256 * 1024 - tip_sz, (
        f"Banner tile too large for 256 KiB asset pool: {banner_sz} + {tip_sz} > 262144"
    )

    # Store each column contiguously for sequential writes to the portrait GOP.
    data = bytearray()

    def tile(image, origin):
        x, y = origin
        offset = len(data)
        data.extend(image.transpose(Image.Transpose.TRANSPOSE).tobytes())
        return f"{{{offset}, {x}, {y}, {image.width}, {image.height}}}"

    header = [
        f"/* Generated by render_assets.py --theme {theme}. RGB888 offsets are in bytes. */",
        "typedef struct { uint32_t offset; uint16_t x, y, w, h; } Tile;",
        "enum {",
        *(f"    STATUS_{name}," for name, _, _ in MESSAGES),
        "    STATUS_COUNTDOWN",
        "};",
        "static const Tile backdrop = " + tile(background, (0, 0)) + ";",
        "static const Tile highlight[] = {",
        *(f"    {tile(image, pos)}," for image, pos in highlights),
        "};",
        "static const Tile banner[] = {",
        *(f"    {tile(image, status_rect[:2])}," for image in banners),
        "};",
        "static const Tile progress = " + tile(bar, track_rect[:2]) + ";",
        "static const Tile moving_tip = " + tile(tip, (0, 0)) + ";",
    ]
    (SRC / "menu_assets.rgb").write_bytes(data)
    (SRC / "menu_assets.h").write_text("\n".join(header) + "\n", encoding="ascii", newline="\n")
    print(f"Theme '{theme}': rendered {len(data):,} bytes for {len(highlights)} choices and {len(banners)} banners.")

    if preview_dir is not None:
        preview_dir.mkdir(parents=True, exist_ok=True)
        for idx, tag in [(0, "android"), (1, "macos"), (2, "shutdown")]:
            comp = background.copy()
            h_img, h_pos = highlights[idx]
            comp.paste(h_img, h_pos)
            if idx == 2:
                comp.paste(banners[0], status_rect[:2])  # PAUSED
            else:
                comp.paste(banners[-1], status_rect[:2])  # 8s countdown
                comp.paste(bar, track_rect[:2])
            out_png = preview_dir / f"preview_{theme}_{tag}.png"
            comp.resize((1520, 952), Image.Resampling.LANCZOS).save(out_png)
            print(f"Saved preview: {out_png}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--theme", choices=("legion", "nebula-dark"), default="legion",
                        help="Visual theme to render (default: legion)")
    parser.add_argument("--medium", type=Path, default=MEDIUM_FONT, help="Noto Sans SC Medium font")
    parser.add_argument("--bold", type=Path, default=BOLD_FONT, help="Noto Sans SC Bold font")
    parser.add_argument("--preview-dir", type=Path, default=None,
                        help="Optional directory to save 1520x952 PNG previews of all states")
    args = parser.parse_args()
    MEDIUM_FONT, BOLD_FONT = args.medium, args.bold
    for path in (MEDIUM_FONT, BOLD_FONT):
        if not path.is_file():
            parser.error(f"Font not found: {path}. Set --medium and --bold to local font files.")
    render(theme=args.theme, preview_dir=args.preview_dir)
