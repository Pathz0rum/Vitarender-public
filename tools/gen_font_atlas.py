#!/usr/bin/env python3
"""
Generate a crisp, smooth anti-aliased sans-serif glyph atlas (256x128, 4-bit packed alpha)
for VitaRender's built-in HUD, splash prompt, and options menu.
Zero pixel art; smooth proportional typography with arrows and degree sign.
"""
import os
import sys
from PIL import Image, ImageDraw, ImageFont

SCRIPT_DIR = os.path.dirname(os.path.abspath(__file__))

FONT_CANDIDATES = [
    os.path.join(SCRIPT_DIR, "fonts", "Inter.ttf"),
]

ATLAS_W = 256
ATLAS_H = 128
FONT_PX = 16  # Native 1:1 height at 960x544 (super crisp in a 24px compact bar)

def pick_font():
    for p in FONT_CANDIDATES:
        if os.path.exists(p):
            f = ImageFont.truetype(p, FONT_PX)
            try:
                f.set_variation_by_axes([FONT_PX, 600])  # Optical size 16, SemiBold
            except Exception:
                pass
            return f, p
    raise SystemExit("No open-license TrueType font found in tools/fonts/")

def main():
    out_path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(__file__), "..", "src", "vren_font_atlas.h"
    )
    font, font_path = pick_font()
    ascent, descent = font.getmetrics()
    line_h = ascent + descent

    # 95 ASCII glyphs (32..126) + 3 special HUD symbols mapped to 127..129:
    #   127 ('\x7F') = '↓' (min arrow)
    #   128 ('\x80') = '↑' (max arrow)
    #   129 ('\x81') = '°' (degree sign)
    chars = [chr(c) for c in range(32, 127)] + ["\u2193", "\u2191", "\u00b0"]

    img = Image.new("L", (ATLAS_W, ATLAS_H), 0)
    draw = ImageDraw.Draw(img)

    # Top-left 4x4 block is solid white (255) so solid rectangles share the exact same
    # atlas texture and draw call as text (UV = (1.5/256, 1.5/128)).
    for y in range(4):
        for x in range(4):
            img.putpixel((x, y), 255)

    glyphs = []
    cx, cy, row_h = 6, 1, 0

    for ch in chars:
        adv = int(round(font.getlength(ch)))
        if ch == " ":
            glyphs.append((0, 0, 0, 0, 0, 0, max(adv, 4)))
            continue

        bbox = font.getbbox(ch, anchor="ls")  # baseline-aligned bbox
        if not bbox:
            glyphs.append((0, 0, 0, 0, 0, 0, max(adv, 4)))
            continue

        x0, y0, x1, y1 = bbox
        gw = max(1, x1 - x0)
        gh = max(1, y1 - y0)

        if cx + gw + 2 >= ATLAS_W:
            cx = 1
            cy += row_h + 2
            row_h = 0
        if cy + gh + 2 >= ATLAS_H:
            raise SystemExit(f"Atlas overflow at char {repr(ch)} (cy={cy}, gh={gh})")

        # Draw crisp anti-aliased glyph with 1px padding
        tmp = Image.new("L", (gw + 4, gh + 4), 0)
        td = ImageDraw.Draw(tmp)
        td.text((2 - x0, 2 - y0), ch, fill=255, font=font, anchor="ls")
        # Crop exact glyph region
        crop = tmp.crop((2, 2, 2 + gw, 2 + gh))
        img.paste(crop, (cx, cy))

        # Store top-relative yoff (ascent + y0) so y=0 is top of line box
        glyphs.append((cx, cy, gw, gh, x0, ascent + y0, max(adv, 1)))
        cx += gw + 2
        if gh > row_h:
            row_h = gh

    # 8 crisp 4x-supersampled PlayStation button icons appended at 0x82..0x89:
    #   0x82 = Cross (X)    0x83 = Circle (O)   0x84 = Triangle   0x85 = Square
    #   0x86 = D-Pad (+)    0x87 = L shoulder   0x88 = R shoulder 0x89 = D-Pad L/R
    SS = 4

    def render_ps_icon(kind, iw, ih):
        hi = Image.new("L", (iw * SS, ih * SS), 0)
        d = ImageDraw.Draw(hi)
        W, H = iw * SS, ih * SS
        m = 2
        ring_w = int(1.35 * SS)
        sym_w  = int(1.75 * SS)
        if kind in ("cross", "circle", "triangle", "square"):
            # Subtle circular PlayStation button rim + bold inner symbol
            d.ellipse((m, m, W - m - 1, H - m - 1), outline=155, width=ring_w)
            pad = int(4.2 * SS)
            if kind == "cross":
                d.line((pad, pad, W - pad - 1, H - pad - 1), fill=255, width=sym_w)
                d.line((W - pad - 1, pad, pad, H - pad - 1), fill=255, width=sym_w)
            elif kind == "circle":
                cp = int(3.8 * SS)
                d.ellipse((cp, cp, W - cp - 1, H - cp - 1), outline=255, width=sym_w)
            elif kind == "triangle":
                top = (W * 0.5, int(3.2 * SS))
                bl  = (int(3.6 * SS), H - int(3.8 * SS))
                br  = (W - int(3.6 * SS), H - int(3.8 * SS))
                d.line([top, br, bl, top], fill=255, width=sym_w, joint="curve")
            elif kind == "square":
                sp = int(4.2 * SS)
                d.rectangle((sp, sp, W - sp - 1, H - sp - 1), outline=255, width=sym_w)
        elif kind == "dpad":
            # Authentic PlayStation cross D-Pad
            arm = int(2.6 * SS)
            mid_x, mid_y = W // 2, H // 2
            r = int(1.2 * SS)
            d.rounded_rectangle((mid_x - arm, m, mid_x + arm, H - m - 1), radius=r, fill=245)
            d.rounded_rectangle((m, mid_y - arm, W - m - 1, mid_y + arm), radius=r, fill=245)
            # Subtle dark center dimple for crisp PlayStation D-Pad depth
            c = int(1.6 * SS)
            d.ellipse((mid_x - c, mid_y - c, mid_x + c, mid_y + c), fill=40)
        elif kind == "dpad_lr":
            # Crisp left/right directional arrows (< >)
            cy_m = H // 2
            d.polygon([(m + 1, cy_m), (W // 2 - int(1.2 * SS), int(3.0 * SS)), (W // 2 - int(1.2 * SS), H - int(3.0 * SS))], fill=250)
            d.polygon([(W - m - 2, cy_m), (W // 2 + int(1.2 * SS), int(3.0 * SS)), (W // 2 + int(1.2 * SS), H - int(3.0 * SS))], fill=250)
        elif kind in ("L", "R"):
            # Rounded PlayStation L / R shoulder button pill
            d.rounded_rectangle((m, m, W - m - 1, H - m - 1), radius=int(4.2 * SS), fill=55, outline=240, width=int(1.35 * SS))
            sf = ImageFont.truetype(font_path, int(10.5 * SS))
            try:
                sf.set_variation_by_axes([14, 700])
            except Exception:
                pass
            d.text((W * 0.5, H * 0.54), kind, fill=255, font=sf, anchor="mm")
        return hi.resize((iw, ih), Image.Resampling.LANCZOS)

    ps_specs = [
        ("cross",    15, 15, 17),
        ("circle",   15, 15, 17),
        ("triangle", 15, 15, 17),
        ("square",   15, 15, 17),
        ("dpad",     15, 15, 17),
        ("L",        20, 14, 22),
        ("R",        20, 14, 22),
        ("dpad_lr",  16, 14, 18),
    ]
    for kind, iw, ih, adv in ps_specs:
        if cx + iw + 2 >= ATLAS_W:
            cx = 1
            cy += row_h + 2
            row_h = 0
        if cy + ih + 2 >= ATLAS_H:
            raise SystemExit(f"Atlas overflow at icon {kind} (cy={cy}, ih={ih})")
        ic = render_ps_icon(kind, iw, ih)
        img.paste(ic, (cx, cy))
        yoff = max(0, (line_h - ih) // 2)
        glyphs.append((cx, cy, iw, ih, 1, yoff, adv))
        cx += iw + 2
        if ih > row_h:
            row_h = ih

    # Pack 256x128 alpha pixels as 4-bit nibbles (16 KiB static const array)
    raw = img.tobytes()
    packed = bytearray(len(raw) // 2)
    for i in range(0, len(raw), 2):
        lo = min(15, (raw[i] + 8) >> 4)
        hi = min(15, (raw[i + 1] + 8) >> 4)
        packed[i // 2] = lo | (hi << 4)

    with open(out_path, "w", encoding="utf-8") as f:
        f.write("/* Auto-generated by VitaRender/tools/gen_font_atlas.py — do not edit by hand */\n")
        f.write(f"/* Source: {os.path.basename(font_path)} SemiBold (SIL OFL 1.1) @ {FONT_PX}px, 256x128 4-bit packed alpha */\n")
        f.write("#ifndef VREN_FONT_ATLAS_HEADER_H\n#define VREN_FONT_ATLAS_HEADER_H\n\n#include <stdint.h>\n\n")
        f.write(f"#define VREN_FONT_ATLAS_W {ATLAS_W}u\n")
        f.write(f"#define VREN_FONT_ATLAS_H {ATLAS_H}u\n")
        f.write(f"#define VREN_FONT_LINE_H  {line_h}u\n")
        f.write(f"#define VREN_FONT_ASCENT  {ascent}u\n")
        f.write(f"#define VREN_FONT_COUNT   {len(glyphs)}u\n")
        f.write("#define VREN_CH_DOWN      \"\\x7F\"\n")
        f.write("#define VREN_CH_UP        \"\\x80\"\n")
        f.write("#define VREN_CH_DEG       \"\\x81\"\n")
        f.write("#define VREN_CH_CROSS     \"\\x82\"\n")
        f.write("#define VREN_CH_CIRCLE    \"\\x83\"\n")
        f.write("#define VREN_CH_TRIANGLE  \"\\x84\"\n")
        f.write("#define VREN_CH_SQUARE    \"\\x85\"\n")
        f.write("#define VREN_CH_DPAD      \"\\x86\"\n")
        f.write("#define VREN_CH_L         \"\\x87\"\n")
        f.write("#define VREN_CH_R         \"\\x88\"\n")
        f.write("#define VREN_CH_DPAD_LR   \"\\x89\"\n\n")
        f.write("typedef struct VrenGlyph {\n")
        f.write("    uint16_t x, y;\n")
        f.write("    uint8_t  w, h;\n")
        f.write("    int8_t   xoff, yoff;\n")
        f.write("    uint8_t  adv;\n")
        f.write("} VrenGlyph;\n\n")
        f.write(f"static const VrenGlyph k_vren_glyphs[{len(glyphs)}] = {{\n")
        for idx, g in enumerate(glyphs):
            f.write(f"    {{{g[0]:3d},{g[1]:3d},{g[2]:2d},{g[3]:2d},{g[4]:3d},{g[5]:3d},{g[6]:2d}}},")
            if (idx % 4) == 3:
                f.write("\n")
        if (len(glyphs) % 4) != 0:
            f.write("\n")
        f.write("};\n\n")
        f.write(f"static const uint8_t k_vren_font_nibble[{len(packed)}] = {{\n")
        for i in range(0, len(packed), 16):
            chunk = ",".join(f"0x{b:02X}" for b in packed[i:i + 16])
            f.write(f"    {chunk},\n")
        f.write("};\n\n#endif /* VREN_FONT_ATLAS_H */\n")

    print(f"Generated {out_path} ({len(glyphs)} glyphs, line_h={line_h}, used_y={cy + row_h}/{ATLAS_H}, {len(packed)} bytes)")

if __name__ == "__main__":
    main()
