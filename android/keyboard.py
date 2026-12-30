#!/usr/bin/env python3
"""Draws the keys for keyboard.cpp. Usage: keyboard.py <folder>

Makes `keyboard.keys` (a line for every key: code of linux/input-event-codes.h, place, size) and
`keyboard.gray` (two pictures of kWidth x kHeight, without and with shift: 0 is the ground,
kFace a key, 255 its sign). Their form is that of the keyboard on a screen of 20:9. Needs ImageMagick and the font DejaVu Sans.
"""
import subprocess
import sys

COLUMNS, ROWS, WIDTH, HEIGHT, FACE = 15, 5, 2400, 460, 96
ENTER, SHIFT, SPACE, LEFT, RIGHT, BACKSPACE, TAB = 28, 42, 57, 105, 106, 14, 15


def row(y, x, first, plain, shifted):
    return [(first + i, x + i, y, 1, 1, a, b) for i, (a, b) in enumerate(zip(plain, shifted))]


KEYS = [(41, 0, 0, 1, 1, '`', '~'), *row(0, 1, 2, '1234567890-=', '!@#$%^&*()_+'), (BACKSPACE, 13, 0, 2, 1, '⌫', '⌫'),
        (TAB, 0, 1, 1.5, 1, '⇥', '⇥'), *row(1, 1.5, 16, 'qwertyuiop[]', 'QWERTYUIOP{}'), (43, 13.5, 1, 1.5, 1, '\\', '|'),
        (1, 0, 2, 1.75, 1, 'Esc', 'Esc'), *row(2, 1.75, 30, "asdfghjkl;'", 'ASDFGHJKL:"'), (ENTER, 12.75, 2, 2.25, 1, '⏎', '⏎'),
        (SHIFT, 0, 3, 2.25, 1, '⇧', '⇧'), *row(3, 2.25, 44, 'zxcvbnm,./', 'ZXCVBNM<>?'), (SHIFT, 12.25, 3, 2.75, 1, '⇧', '⇧'),
        (0, 0, 4, 1.25, 1, '▼', '▼'), (-1, 1.25, 4, 1, 1, 'Log', 'Log'), (SPACE, 2.25, 4, 8.75, 1, '', ''), (LEFT, 11, 4, 2, 1, '←', '←'), (RIGHT, 13, 4, 2, 1, '→', '→')]


def draw(sign):
    commands = ['convert', '-size', f'{WIDTH}x{HEIGHT}', 'xc:black', '-fill', f'gray({FACE})']
    cell_x, cell_y, gap = WIDTH / COLUMNS, HEIGHT / ROWS, 6
    for _, x, y, w, h, *_ in KEYS:
        commands += ['-draw', f'roundrectangle {x * cell_x + gap},{y * cell_y + gap} {(x + w) * cell_x - gap},{(y + h) * cell_y - gap} 14,14']
    commands += ['-fill', 'white', '-font', 'DejaVu-Sans', '-gravity', 'center']
    for key in KEYS:
        _, x, y, w, h = key[:5]
        text = key[sign]
        if text:
            commands += ['-pointsize', '32' if len(text) > 1 else '44', '-annotate', f'{(x + w / 2) * cell_x - WIDTH / 2:+.0f}{(y + h / 2) * cell_y - HEIGHT / 2:+.0f}', text.replace('\\', '\\\\').replace('%', '%%')]
    return subprocess.run(commands + ['-depth', '8', 'gray:-'], stdout=subprocess.PIPE, check=True).stdout


folder = sys.argv[1]
with open(folder + '/keyboard.keys', 'w') as f:
    f.write(f'cells {COLUMNS} {ROWS}\n' + ''.join(f'{c} {x} {y} {w} {h}\n' for c, x, y, w, h, *_ in KEYS))
pictures = draw(5) + draw(6)
assert len(pictures) == 2 * WIDTH * HEIGHT
with open(folder + '/keyboard.gray', 'wb') as f:
    f.write(pictures)
