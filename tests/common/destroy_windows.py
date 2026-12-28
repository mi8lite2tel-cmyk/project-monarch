#!/usr/bin/env python3
"""Destroys all windows on an X display, as Android does with the window of a hidden app.

Usage: destroy_windows.py <display>
"""
import ctypes
import sys
from ctypes import POINTER, byref, c_uint, c_ulong, c_void_p

x11 = ctypes.CDLL("libX11.so.6")
x11.XOpenDisplay.restype = c_void_p
x11.XDefaultRootWindow.restype = c_ulong
display = c_void_p(x11.XOpenDisplay(sys.argv[1].encode()))
if not display:
    sys.exit(f"no X server {sys.argv[1]}")
root, parent, windows, count = c_ulong(), c_ulong(), POINTER(c_ulong)(), c_uint()
x11.XQueryTree(display, c_ulong(x11.XDefaultRootWindow(display)), byref(root), byref(parent), byref(windows), byref(count))
for window in windows[: count.value]:
    x11.XDestroyWindow(display, c_ulong(window))
x11.XSync(display, 0)
print(count.value)
