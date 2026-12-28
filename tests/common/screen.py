#!/usr/bin/env python3
"""Uses the X server inside monarch-run, started with MONARCH_SCREEN=<size>:<directory>.
screen.py <directory> picture <file.ppm>    saves what is on the screen
screen.py <directory> <x,y | key:Name>...   clicks and types"""
import os
import sys
import time

KEYS = {"Escape": 1, "BackSpace": 14, "Return": 28, "Up": 103, "Left": 105, "Right": 106, "Down": 108}  # linux/input-event-codes.h


def picture(directory, output):
    while not (os.path.exists(f"{directory}/screen") and os.path.getsize(f"{directory}/screen")):
        time.sleep(0.1)
    while True:
        with open(f"{directory}/screen", "rb") as f:
            data = f.read()
            f.seek(0)
            head = f.read(12)
        width, height, count = (int.from_bytes(head[i:i + 4], "little") for i in (0, 4, 8))
        if count and count % 2 == 0 and data[:12] == head:  # not in the middle of a new picture
            break
        time.sleep(0.01)
    pixels = data[16:16 + width * height * 4]
    rgb = bytearray(width * height * 3)
    for to, start in enumerate((2, 1, 0)):
        rgb[to::3] = pixels[start::4]
    with open(output, "wb") as f:
        f.write(b"P6 %d %d 255\n" % (width, height) + rgb)


def act(directory, actions):
    with open(f"{directory}/input", "w") as pipe:
        def send(line):
            print(line, file=pipe, flush=True)
            time.sleep(0.5)  # long enough for a game that runs under an emulator to see every event

        for action in actions:
            if action.startswith("key:"):
                what = f"key {KEYS[action[4:]]}"
            else:
                send("motion %s %s" % tuple(action.split(",")))
                what = "button 1"
            send(f"{what} 1")
            send(f"{what} 0")


directory, *rest = sys.argv[1:]
if rest[0] == "picture":
    picture(directory, rest[1])
else:
    act(directory, rest)
