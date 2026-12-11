#!/usr/bin/env python3
"""Render a mobile terminal recording with the showcase intro and keycaps."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

from PIL import Image
from postprocess import (active_keys_at, build_intro_frames, decode_input_bytes,
                         draw_keycaps, group_chords, load_font)


STEP_MS = 20  # 50 fps, representable exactly in GIF centiseconds.


def render(cast, destination, title):
    with cast.open() as stream:
        header = json.loads(next(stream))
        events = [json.loads(line) for line in stream]
    stop = next(i for i in reversed(range(len(events)))
                if events[i][1:] == ['i', '\x03'])
    keys = []
    visible = cast.with_name('visible.cast')
    with visible.open('w') as stream:
        print(json.dumps(dict(header, title=title)), file=stream)
        for t, kind, data in events[:stop]:
            if kind == 'o':
                print(json.dumps([t, kind, data.replace('\xa0', ' ')]), file=stream)
            elif kind == 'i':
                keys.extend((round(t * 1000), key) for key in decode_input_bytes(data))
    keys = group_chords(keys)
    raw = cast.with_suffix('.gif')
    subprocess.run([os.environ.get('AGG', 'agg'), '-q', '--theme', 'kanagawa-dragon',
                    '--font-family', 'JetBrains Mono', '--font-size', os.getenv('POST_FONT_SIZE', '36'),
                    '--line-height', '1.10', '--fps-cap', str(1000 // STEP_MS),
                    '--idle-time-limit', '120', '--last-frame-duration', '0.1',
                    str(visible), str(raw)], check=True)

    frames, delays = [], []
    font, small = load_font(48), load_font(20)
    logo = Path(__file__).resolve().parents[1] / 'favicon.png'
    with Image.open(raw) as gif:
        index, boundary = -1, 0
        last = None
        for t in range(0, round(events[stop][0] * 1000), STEP_MS):
            if t >= boundary and index < gif.n_frames - 1:
                while t >= boundary and index < gif.n_frames - 1:
                    index += 1
                    gif.seek(index)
                    boundary += gif.info.get('duration', STEP_MS)
                # Reserve a terminal-colored strip so keycaps never cover output.
                screen = Image.new('RGBA', (gif.width, gif.height + 138),
                                   gif.convert('RGB').getpixel((0, 0)))
                screen.paste(gif.convert('RGB'), (0, 0))
            if not frames:
                if all(low == high for low, high in screen.getextrema()[:3]):
                    continue
                for image, delay in build_intro_frames(screen, logo, step_ms=STEP_MS):
                    frames.append(image.convert('P', palette=Image.Palette.ADAPTIVE))
                    delays.append(delay)
            active = active_keys_at(keys, t)
            state = (index, active)
            if state == last:
                delays[-1] += STEP_MS
                continue
            last = state
            image = draw_keycaps(screen, active, font, small, scale=1.75) if active else screen
            frames.append(image.convert('RGB').convert('P', palette=Image.Palette.ADAPTIVE))
            delays.append(STEP_MS)

    delays[-1] += 3000  # Leave the result on screen before the loop restarts.
    out = cast.with_name('finished.gif')
    frames[0].save(out, save_all=True, append_images=frames[1:], duration=delays,
                   loop=0, optimize=True)
    shutil.copyfile(out, destination)
    print(f'Rendered {destination.name}')


if __name__ == '__main__':
    render(Path(sys.argv[1]), Path(sys.argv[2]), sys.argv[3])
