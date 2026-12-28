#!/usr/bin/env python3
"""Clicks and types on an X display. Usage: input.py <display> <x,y | key:Name>..."""
import ctypes
import sys
import time

x11, xtst = ctypes.CDLL("libX11.so.6"), ctypes.CDLL("libXtst.so.6")
x11.XOpenDisplay.restype = ctypes.c_void_p
display = ctypes.c_void_p(x11.XOpenDisplay(sys.argv[1].encode()))
if not display:
    sys.exit(f"cannot open display {sys.argv[1]}")


def send(fake_event, *arguments):
    fake_event(display, *arguments, 0)
    x11.XSync(display, 0)
    time.sleep(0.5)  # long enough for a game that runs under an emulator to see every event


for action in sys.argv[2:]:
    if action.startswith("key:"):
        code = x11.XKeysymToKeycode(display, x11.XStringToKeysym(action[4:].encode()))
        event, what = xtst.XTestFakeKeyEvent, code
    else:
        send(xtst.XTestFakeMotionEvent, -1, *map(int, action.split(",")))
        event, what = xtst.XTestFakeButtonEvent, 1
    send(event, what, 1)
    send(event, what, 0)
