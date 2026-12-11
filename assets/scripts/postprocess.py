#!/usr/bin/env python3
#
#    This file is a part of the Koshka shell, (c) toiletbril, 2026
#    See the top-level LICENSE file for the licensing information.
#
# Post-processes an agg-rendered GIF for the showcase demo: prepends a blurred
# terminal intro with the square kosh favicon logo that smoothly fades out and
# unblurs into the live recording, and overlays pressed shortcut keycaps in the
# bottom-right corner synchronized with the asciicast input stream.

import json
import math
import os
import subprocess
import sys
import tempfile
from PIL import Image, ImageDraw, ImageFilter, ImageFont


def load_font(size):
    candidates = [
        os.path.expanduser("~/Library/Fonts/JetBrainsMonoNL-SemiBold.ttf"),
        os.path.expanduser("~/Library/Fonts/JetBrainsMono-SemiBold.ttf"),
        os.path.expanduser("~/Library/Fonts/JetBrainsMono[wght].ttf"),
        "/System/Library/Fonts/SFNSMono.ttf",
        "/System/Library/Fonts/Menlo.ttc",
        "/usr/share/fonts/truetype/jetbrains-mono/JetBrainsMono-SemiBold.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf",
    ]
    for path in candidates:
        if os.path.isfile(path):
            try:
                return ImageFont.truetype(path, size)
            except OSError:
                continue
    return ImageFont.load_default()


def parse_key_log(path, idle_limit=None):
    """Parse a JSONL key log or asciicast v3 file with 'i' events into (t_ms, label)."""
    events = []
    if not path or not os.path.isfile(path):
        return events

    with open(path, "r", encoding="utf-8") as f:
        lines = [line.strip() for line in f if line.strip()]

    if not lines:
        return events

    first = json.loads(lines[0])
    # Format A: explicit key log from showcase.sh: {"t": float_sec, "label": "Tab"}
    if isinstance(first, dict) and "label" in first:
        for line in lines:
            rec = json.loads(line)
            events.append((int(round(rec["t"] * 1000.0)), rec["label"]))
        return events

    # Format B: asciicast v3 with 'i' input events
    if idle_limit is None and isinstance(first, dict):
        idle_limit = float(first.get("idle_time_limit") or 5.0)
    elif idle_limit is None:
        idle_limit = 5.0

    t = 0.0
    for line in lines[1:]:
        row = json.loads(line)
        if not isinstance(row, list) or len(row) < 3:
            continue
        dt, kind, data = row[0], row[1], row[2]
        t += min(float(dt), idle_limit)
        if kind == "i":
            for label in decode_input_bytes(data):
                events.append((int(round(t * 1000.0)), label))
    return events


def decode_input_bytes(data):
    """Map raw terminal input bytes/sequences into readable keycap labels (all keys)."""
    if not data:
        return []
    # Ignore terminal cursor position reports (CSI row;col R) and DA/kitty replies
    if data.startswith("\x1b[") and (data.endswith("R") or data.endswith("c")):
        return []
    table = {
        "\t": "Tab",
        "\r": "Enter",
        "\n": "Enter",
        " ": "Space",
        "\x1b": "Esc",
        "\x7f": "⌫",
        "\x08": "⌫",
        "\x01": "Ctrl+A",
        "\x04": "Ctrl+D",
        "\x05": "Ctrl+E",
        "\x06": "Ctrl+F",
        "\x0b": "Ctrl+K",
        "\x0c": "Ctrl+L",
        "\x12": "Ctrl+R",
        "\x15": "Ctrl+U",
        "\x16": "Ctrl+V",
        "\x17": "Ctrl+W",
        "\x18": "Ctrl+X",
        "\x1a": "Ctrl+Z",
        "\x1bx": "Alt+X",
        "\x1b\r": "Alt+Enter",
        "\x1b[A": "↑",
        "\x1b[B": "↓",
        "\x1b[C": "→",
        "\x1b[D": "←",
        "\x1b[H": "Home",
        "\x1b[F": "End",
        "\x1b[Z": "Shift+Tab",
        "\x1b[1;2H": "Shift+Home",
        "\x1b[1;5H": "Ctrl+Home",
        "\x1b[1;5F": "Ctrl+End",
        "\x1b[1;5C": "Ctrl+→",
        "\x1b[1;5D": "Ctrl+←",
        "\x1b[13;5u": "Ctrl+Enter",
        "\x1b[27;5;13~": "Ctrl+Enter",
        "\x1b[122;6u": "Ctrl+Shift+Z",
        "\x1b[90;6u": "Ctrl+Shift+Z",
        "\x1b[27;6;90~": "Ctrl+Shift+Z",
    }
    if data in table:
        return [table[data]]
    # Ignore unknown escape sequences
    if data.startswith("\x1b"):
        return []
    # Printable ASCII / UTF-8 characters (one keycap per character)
    out = []
    for ch in data:
        if ch == " ":
            out.append("Space")
        elif ch in ("\r", "\n"):
            out.append("Enter")
        elif ch == "\t":
            out.append("Tab")
        elif ch in ("\x7f", "\x08"):
            out.append("⌫")
        elif ord(ch) >= 32 and ch.isprintable():
            out.append(ch)
    return out


def group_chords(events):
    """Merge rapid 2-key chords like Ctrl+X followed by Ctrl+F into 'Ctrl+X Ctrl+F'."""
    merged = []
    i = 0
    while i < len(events):
        t, label = events[i]
        if (
            label == "Ctrl+X"
            and i + 1 < len(events)
            and events[i + 1][1] == "Ctrl+F"
            and events[i + 1][0] - t <= 450
        ):
            merged.append((t, "Ctrl+X Ctrl+F"))
            i += 2
            continue
        merged.append((t, label))
        i += 1
    return merged


def is_special_key(label):
    return len(label) > 1 or label in ("↑", "↓", "←", "→", "⌫")


def draw_keycaps(base_rgba, active_keys, font, font_small, scale=1):
    """Render larger macOS/mechanical-style keycap badges in the bottom-right corner."""
    if not active_keys:
        return base_rgba

    w, h = base_rgba.size
    overlay = Image.new("RGBA", (w, h), (0, 0, 0, 0))
    draw = ImageDraw.Draw(overlay)

    pad_x = round(18 * scale)
    min_key_w = round(50 * scale)
    key_h = round(52 * scale)
    gap = round(10 * scale)
    margin_r = 24
    margin_b = 22
    radius = round(12 * scale)
    max_hud_w = int(w * 0.78)

    # Measure pills and keep as many recent keys as fit cleanly inside max_hud_w
    measured = []
    for label, alpha_f, is_newest in active_keys:
        bbox = draw.textbbox((0, 0), label, font=font)
        tw = bbox[2] - bbox[0]
        th = bbox[3] - bbox[1]
        pw = max(min_key_w, tw + pad_x * 2)
        measured.append((label, pw, key_h, tw, th, bbox[0], bbox[1], alpha_f, is_newest))

    pills = []
    running_w = 0
    for item in reversed(measured):
        add_w = item[1] + (gap if pills else 0)
        if pills and running_w + add_w > max_hud_w:
            break
        pills.append(item)
        running_w += add_w
    pills.reverse()

    total_w = sum(p[1] for p in pills) + gap * (len(pills) - 1)
    cur_x = w - margin_r - total_w

    for label, pw, ph, tw, th, bx, by, alpha_f, is_newest in pills:
        y0 = h - margin_b - ph
        x0 = cur_x
        x1 = x0 + pw
        y1 = y0 + ph

        special = is_special_key(label)
        a_bg = int(236 * alpha_f)
        a_border = int((245 if is_newest else (195 if special else 155)) * alpha_f)
        a_shadow = int(170 * alpha_f)
        a_text = int(255 * alpha_f)

        # 3D keycap bottom lip / drop shadow
        draw.rounded_rectangle(
            [x0, y0 + 5, x1, y1 + 5],
            radius=radius,
            fill=(6, 6, 8, a_shadow),
        )

        # Keycap body: warm crimson accent on newest key or modifier/shortcut, charcoal on normal chars
        if is_newest:
            bg = (58, 41, 45, a_bg)
            border = (214, 124, 118, a_border)
        elif special:
            bg = (42, 37, 42, a_bg)
            border = (158, 126, 122, a_border)
        else:
            bg = (30, 30, 35, a_bg)
            border = (112, 109, 104, a_border)

        draw.rounded_rectangle(
            [x0, y0, x1, y1],
            radius=radius,
            fill=bg,
            outline=border,
            width=2 if (is_newest or special) else 1,
        )

        # Subtle top inner highlight
        draw.line(
            [x0 + radius, y0 + 2, x1 - radius, y0 + 2],
            fill=(255, 242, 238, int(45 * alpha_f)),
            width=1,
        )

        # Center glyph cleanly inside fixed-height keycap
        tx = x0 + (pw - tw) / 2.0 - bx
        ty = y0 + (ph - th) / 2.0 - by - 1
        fg = (248, 242, 232, a_text) if is_newest else (216, 212, 204, a_text)
        draw.text((tx, ty), label, font=font, fill=fg)

        cur_x = x1 + gap

    return Image.alpha_composite(base_rgba, overlay)

def ease_in_out_cubic(t):
    if t <= 0.0:
        return 0.0
    if t >= 1.0:
        return 1.0
    if t < 0.5:
        return 4.0 * t * t * t
    return 1.0 - ((-2.0 * t + 2.0) ** 3) / 2.0


def build_intro_frames(first_frame_rgb, logo_path, hold_ms=1050, transition_ms=650, step_ms=50):
    """Create blurred terminal intro frames with the square kosh logo fading out and unblurring."""
    w, h = first_frame_rgb.size
    first_rgba = first_frame_rgb.convert("RGBA")

    logo = Image.open(logo_path).convert("RGBA")
    # Crop transparent border slightly so the square sits crisply
    bbox = logo.getbbox()
    if bbox:
        logo = logo.crop(bbox)

    # Size the square logo nicely (~36% of terminal height)
    logo_side = int(round(min(w, h) * 0.38))
    logo_resized = logo.resize((logo_side, logo_side), Image.Resampling.LANCZOS)

    # Create soft drop shadow behind the square logo
    shadow_pad = 32
    shadow_canvas = Image.new(
        "RGBA",
        (logo_side + shadow_pad * 2, logo_side + shadow_pad * 2),
        (0, 0, 0, 0),
    )
    shadow_alpha = logo_resized.split()[3]
    shadow_solid = Image.new("RGBA", (logo_side, logo_side), (0, 0, 0, 165))
    shadow_solid.putalpha(shadow_alpha.point(lambda a: int(a * 0.65)))
    shadow_canvas.paste(shadow_solid, (shadow_pad, shadow_pad + 8))
    shadow_canvas = shadow_canvas.filter(ImageFilter.GaussianBlur(radius=14))

    max_blur = 14.0
    max_dim = 0.42  # Dark scrim over blurred terminal so the logo pops cleanly

    def render_intro_step(progress):
        """progress=0.0 -> fully blurred + full logo; progress=1.0 -> sharp terminal, no logo."""
        eased = ease_in_out_cubic(progress)
        blur_r = max_blur * (1.0 - eased)
        logo_alpha = 1.0 - eased
        dim_alpha = max_dim * (1.0 - eased)

        if blur_r > 0.25:
            bg = first_rgba.filter(ImageFilter.GaussianBlur(radius=blur_r))
        else:
            bg = first_rgba.copy()

        if dim_alpha > 0.01:
            scrim = Image.new("RGBA", (w, h), (12, 12, 14, int(255 * dim_alpha)))
            bg = Image.alpha_composite(bg, scrim)

        if logo_alpha > 0.01:
            # Subtle scale-down from 1.0 to 0.92 as it fades out
            scale = 1.0 - 0.08 * eased
            cur_side = max(16, int(round(logo_side * scale)))
            if cur_side == logo_side:
                cur_logo = logo_resized.copy()
                cur_shadow = shadow_canvas.copy()
            else:
                cur_logo = logo.resize((cur_side, cur_side), Image.Resampling.LANCZOS)
                cur_sw = int(round(shadow_canvas.width * scale))
                cur_sh = int(round(shadow_canvas.height * scale))
                cur_shadow = shadow_canvas.resize(
                    (cur_sw, cur_sh), Image.Resampling.BILINEAR
                )

            # Scale alpha channel
            r, g, b, a = cur_logo.split()
            a = a.point(lambda px: int(px * logo_alpha))
            cur_logo = Image.merge("RGBA", (r, g, b, a))

            sr, sg, sb, sa = cur_shadow.split()
            sa = sa.point(lambda px: int(px * logo_alpha))
            cur_shadow = Image.merge("RGBA", (sr, sg, sb, sa))

            sx = (w - cur_shadow.width) // 2
            sy = (h - cur_shadow.height) // 2
            bg.alpha_composite(cur_shadow, (sx, sy))

            lx = (w - cur_logo.width) // 2
            ly = (h - cur_logo.height) // 2
            bg.alpha_composite(cur_logo, (lx, ly))

        return bg.convert("RGB")

    frames = []
    # Keep the fade-in close to 250 ms at either recording cadence.
    fade_in_steps = max(2, round(250 / step_ms))
    for i in range(fade_in_steps):
        p = (i + 1) / float(fade_in_steps)
        eased_in = ease_in_out_cubic(p)
        bg = first_rgba.filter(ImageFilter.GaussianBlur(radius=max_blur))
        scrim = Image.new("RGBA", (w, h), (12, 12, 14, int(255 * max_dim)))
        bg = Image.alpha_composite(bg, scrim)

        scale = 0.94 + 0.06 * eased_in
        cur_side = int(round(logo_side * scale))
        cur_logo = logo.resize((cur_side, cur_side), Image.Resampling.LANCZOS)
        r, g, b, a = cur_logo.split()
        a = a.point(lambda px: int(px * eased_in))
        cur_logo = Image.merge("RGBA", (r, g, b, a))

        cur_shadow = shadow_canvas.resize(
            (int(round(shadow_canvas.width * scale)), int(round(shadow_canvas.height * scale))),
            Image.Resampling.BILINEAR,
        )
        sr, sg, sb, sa = cur_shadow.split()
        sa = sa.point(lambda px: int(px * eased_in))
        cur_shadow = Image.merge("RGBA", (sr, sg, sb, sa))

        bg.alpha_composite(cur_shadow, ((w - cur_shadow.width) // 2, (h - cur_shadow.height) // 2))
        bg.alpha_composite(cur_logo, ((w - cur_logo.width) // 2, (h - cur_logo.height) // 2))
        frames.append((bg.convert("RGB"), step_ms))

    # Hold frame with full square logo on blurred terminal
    frames.append((render_intro_step(0.0), hold_ms))

    # Unblur the terminal as the logo fades away.
    steps = max(2, int(round(transition_ms / step_ms)))
    for i in range(1, steps + 1):
        frames.append((render_intro_step(i / float(steps)), step_ms))

    return frames


def active_keys_at(events, t_ms, hold_ms=1100, fade_ms=240):
    """Return list of (label, alpha_float, is_newest) active at time t_ms."""
    visible = []
    for ev_t, label in events:
        age = t_ms - ev_t
        if age < 0:
            break
        if age <= hold_ms + fade_ms:
            if age <= hold_ms:
                alpha = 1.0
            else:
                alpha = max(0.0, 1.0 - (age - hold_ms) / float(fade_ms))
            visible.append((ev_t, label, alpha))
    if not visible:
        return []
    # Collapse rapid repeated navigation/special keys (e.g. Down x2) while keeping typed letters distinct
    collapsed = []
    for ev_t, label, alpha in visible:
        if (
            collapsed
            and is_special_key(label)
            and collapsed[-1][1] == label
            and (ev_t - collapsed[-1][0]) < 450
        ):
            prev_t, prev_l, _, prev_cnt = collapsed[-1]
            collapsed[-1] = (ev_t, label, alpha, prev_cnt + 1)
        else:
            collapsed.append((ev_t, label, alpha, 1))
    tail = collapsed[-7:]
    out = []
    for idx, (_, label, alpha, cnt) in enumerate(tail):
        text = f"{label} ×{cnt}" if cnt > 1 else label
        is_newest = idx == len(tail) - 1
        out.append((text, alpha, is_newest))
    return out

def encode_gif_ffmpeg(frames_rgb_dur, out_path):
    """Encode a list of (PIL.Image RGB, duration_ms) into a crisp palette-optimized GIF via ffmpeg."""
    with tempfile.TemporaryDirectory(prefix="kosh-gif-") as tmp:
        concat_lines = []
        for idx, (img, dur_ms) in enumerate(frames_rgb_dur):
            frame_path = os.path.join(tmp, f"f_{idx:05d}.png")
            img.save(frame_path, "PNG")
            dur_s = max(0.02, dur_ms / 1000.0)
            concat_lines.append(f"file '{frame_path}'")
            concat_lines.append(f"duration {dur_s:.4f}")
        # ffmpeg concat demuxer needs the final file repeated to honor its duration
        if frames_rgb_dur:
            last_path = os.path.join(tmp, f"f_{len(frames_rgb_dur) - 1:05d}.png")
            concat_lines.append(f"file '{last_path}'")

        concat_file = os.path.join(tmp, "frames.txt")
        with open(concat_file, "w", encoding="utf-8") as f:
            f.write("\n".join(concat_lines) + "\n")

        palette_path = os.path.join(tmp, "palette.png")
        subprocess.run(
            [
                "ffmpeg",
                "-y",
                "-v",
                "error",
                "-f",
                "concat",
                "-safe",
                "0",
                "-i",
                concat_file,
                "-vf",
                "palettegen=max_colors=256:stats_mode=diff",
                palette_path,
            ],
            check=True,
        )
        subprocess.run(
            [
                "ffmpeg",
                "-y",
                "-v",
                "error",
                "-f",
                "concat",
                "-safe",
                "0",
                "-i",
                concat_file,
                "-i",
                palette_path,
                "-lavfi",
                "paletteuse=dither=sierra2_4a:diff_mode=rectangle",
                "-loop",
                "0",
                out_path,
            ],
            check=True,
        )


def main():
    if len(sys.argv) < 5:
        print(
            "usage: postprocess.py INPUT_GIF CAST_OR_KEYLOG LOGO_PNG OUTPUT_GIF [SPEED]",
            file=sys.stderr,
        )
        return 2

    in_gif = sys.argv[1]
    key_source = sys.argv[2]
    logo_png = sys.argv[3]
    out_gif = sys.argv[4]
    speed = float(sys.argv[5]) if len(sys.argv) > 5 else 1.0

    raw_events = parse_key_log(key_source)
    if speed != 1.0 and speed > 0:
        raw_events = [(int(round(t / speed)), lbl) for t, lbl in raw_events]
    key_events = group_chords(raw_events)

    # Extract all frames and timings from agg GIF
    im = Image.open(in_gif)
    base_frames = []
    t_ms = 0
    for i in range(im.n_frames):
        im.seek(i)
        dur = max(20, int(im.info.get("duration", 40)))
        base_frames.append((t_ms, dur, im.convert("RGB")))
        t_ms += dur

    if not base_frames:
        print("postprocess.py: input GIF has no frames", file=sys.stderr)
        return 1

    # Drop leading blank startup frame(s) before the prompt appears, and use
    # the idle prompt frame (before any typing) as the blurred intro backdrop.
    first_nonempty = 0
    for idx, (ft, fdur, frgb) in enumerate(base_frames):
        extrema = frgb.getextrema()
        if any(hi - lo > 25 for lo, hi in extrema):
            first_nonempty = idx
            break

    drop_ms = base_frames[first_nonempty][0]
    if first_nonempty > 0:
        base_frames = [
            (ft - drop_ms, fdur, frgb) for ft, fdur, frgb in base_frames[first_nonempty:]
        ]
        key_events = [(max(0, kt - drop_ms), kl) for kt, kl in key_events]

    intro_bg = base_frames[0][2]
    intro_frames = build_intro_frames(intro_bg, logo_png, hold_ms=1050, transition_ms=650)

    # Trim the idle pause on frame 0 so typing starts right after unblur completes.
    f0_t, f0_dur, f0_rgb = base_frames[0]
    trim_ms = max(0, f0_dur - 220)
    if trim_ms > 0:
        base_frames[0] = (0, f0_dur - trim_ms, f0_rgb)
        for i in range(1, len(base_frames)):
            ft, fdur, frgb = base_frames[i]
            base_frames[i] = (ft - trim_ms, fdur, frgb)
        key_events = [(max(0, kt - trim_ms), kl) for kt, kl in key_events]

    font = load_font(24)
    font_small = load_font(16)

    # Split long static frames where keycaps appear/fade so keycap timing stays snappy
    hold_ms = 1100
    fade_ms = 240
    fade_slice = 80
    # Collect important keycap transition timestamps
    cuts = set()
    for ev_t, _ in key_events:
        cuts.add(ev_t)
        cuts.add(ev_t + hold_ms)
        for step in range(fade_slice, fade_ms + 1, fade_slice):
            cuts.add(ev_t + hold_ms + step)

    final_frames = list(intro_frames)
    for start_t, dur, rgb in base_frames:
        end_t = start_t + dur
        # Find internal cut points strictly inside (start_t, end_t)
        inner = sorted(c for c in cuts if start_t < c < end_t)
        points = [start_t] + inner + [end_t]
        rgba = rgb.convert("RGBA")
        for a, b in zip(points, points[1:]):
            seg_dur = b - a
            if seg_dur < 10:
                continue
            keys = active_keys_at(key_events, a, hold_ms=hold_ms, fade_ms=fade_ms)
            if keys:
                composed = draw_keycaps(rgba, keys, font, font_small).convert("RGB")
            else:
                composed = rgb
            final_frames.append((composed, seg_dur))

    encode_gif_ffmpeg(final_frames, out_gif)
    return 0


if __name__ == "__main__":
    sys.exit(main())
