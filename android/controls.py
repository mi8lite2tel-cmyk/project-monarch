#!/usr/bin/env python3
"""Draws the words of controls.txt for controls.cpp. Usage: controls.py <folder>

Makes `controls.txt` and `controls.gray`: under each other a picture of WIDTH x HEIGHT for every button
in the order of the file, white on black, one byte a pixel. Needs ImageMagick and the font DejaVu Sans.
"""
import os
import subprocess
import sys

WIDTH, HEIGHT = 128, 64  # see controls.cpp

here = os.path.dirname(os.path.abspath(__file__))
text = open(here + '/controls.txt').read()
words = [line.split()[1] for line in text.splitlines() if line.startswith('button ')]
commands = ['convert', '-size', f'{WIDTH}x{HEIGHT * len(words)}', 'xc:black', '-fill', 'white', '-font', 'DejaVu-Sans-Bold', '-gravity', 'north']
for i, word in enumerate(words):
    size = 44 if len(word) < 3 else 36 if len(word) < 5 else 28
    commands += ['-pointsize', str(size), '-annotate', f'+0+{i * HEIGHT + (HEIGHT - size) // 2 - 3}', word]
picture = subprocess.run(commands + ['-depth', '8', 'gray:-'], stdout=subprocess.PIPE, check=True).stdout
assert len(picture) == WIDTH * HEIGHT * len(words)
open(sys.argv[1] + '/controls.gray', 'wb').write(picture)
open(sys.argv[1] + '/controls.txt', 'w').write(text)
