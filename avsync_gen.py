#!/usr/bin/env python3
"""Render AV-sync calibration frames (raw rgb24) to stdout for ffmpeg.

A pointer sweeps a -500..+500 ms scale once per PERIOD seconds. When it crosses
the centre (0 ms) the two top discs flash red and (in the muxed audio) a click
fires on the SAME frame. On playback you read the device's A/V offset off the
scale: where the pointer sits at the instant you SEE the flash vs HEAR the click.
"""
import sys
import numpy as np

W, H = 1024, 576
FPS = 30
DUR = 10
PERIOD = 2.0  # seconds for a full left->right sweep; 0 ms is at mid-sweep

# Palette (matches the classic purple calibration card).
PURPLE = (108, 78, 170)
WHITE = (245, 245, 250)
RED_ON = (224, 74, 74)
RED_OFF = (120, 70, 110)
WAVE = (210, 198, 235)

xL, xR = 150, W - 150          # scale extent (maps to -500..+500 ms)
y_line = int(H * 0.50)         # scale baseline
cx = (xL + xR) // 2
discL = (xL + 70, 150)
discR = (xR - 70, 150)
RAD = 58

YY, XX = np.mgrid[0:H, 0:W]


def disc(img, c, r, color):
    m = (XX - c[0]) ** 2 + (YY - c[1]) ** 2 <= r * r
    img[m] = color


def ring(img, c, r, color, t=4):
    d = (XX - c[0]) ** 2 + (YY - c[1]) ** 2
    m = (d <= r * r) & (d >= (r - t) * r)
    img[m] = color


# Static decaying-sine waveform for the bottom-left (purely decorative cue).
wx0, wx1 = xL, cx - 40
wy = int(H * 0.80)
wxs = np.arange(wx0, wx1)
env = np.exp(-(wxs - wx0) / 90.0)
wys = (wy - 70 * env * np.sin((wxs - wx0) / 6.0)).astype(int)

for f in range(FPS * DUR):
    t = f / FPS
    img = np.empty((H, W, 3), np.uint8)
    img[:] = PURPLE

    phase = (t % PERIOD) / PERIOD          # 0..1 across the scale
    px = int(xL + phase * (xR - xL))
    flash = abs(phase - 0.5) < 0.02        # ~1 frame around 0 ms

    # Scale baseline + ticks (every 50 ms; longer at the labelled points).
    img[y_line - 2:y_line + 2, xL:xR] = WHITE
    for i in range(21):
        tx = int(xL + i / 20 * (xR - xL))
        h = 22 if i % 5 == 0 else 12
        img[y_line - h:y_line + h, max(tx - 1, 0):tx + 1] = WHITE

    # Discs: flash red as the pointer crosses 0 ms.
    col = RED_ON if flash else RED_OFF
    disc(img, discL, RAD, col)
    disc(img, discR, RAD, col)

    # Two hollow rings bottom-right (mirror the reference card).
    ring(img, (cx + 120, wy), 26, WHITE)
    ring(img, (cx + 185, wy), 26, WHITE)

    # Bottom-left waveform.
    img[wy - 1:wy + 1, wx0:wx1] = WAVE
    for k, xx in enumerate(wxs):
        yv = wys[k]
        a, b = sorted((wy, yv))
        img[a:b + 1, xx:xx + 1] = WAVE

    # Pointer (tall white bar) over the scale.
    img[y_line - 70:y_line + 70, max(px - 3, 0):px + 4] = WHITE

    sys.stdout.buffer.write(img.tobytes())

sys.stdout.buffer.flush()
