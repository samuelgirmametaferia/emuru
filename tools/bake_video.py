#!/usr/bin/env python3
"""Bakes demo clips into EMURVID1 (.emv) streams for the Video app.

Header: "EMURVID1" u16 width u16 height u16 fps u16 0 u32 frames u32 frame_bytes u32 0 u32 0
then `frames` RGB565LE frames. Sized to stay small inside the system package.
"""
import os
import struct
import subprocess
import sys

CLIPS = [
    ("fractal-zoom", "mandelbrot=size=256x144:rate=12:end_pts=1000:inner=convergence:"
                     "start_scale=3:end_scale=0.0008:start_x=-0.743643:start_y=0.131825", 8),
]

def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    for name, source, seconds in CLIPS:
        width, height, fps = 256, 144, 12
        raw = subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", source, "-t", str(seconds),
                              "-an", "-pix_fmt", "rgb565le", "-f", "rawvideo", "-"],
                             check=True, stdout=subprocess.PIPE).stdout
        frame_bytes = width * height * 2
        frames = len(raw) // frame_bytes
        header = struct.pack("<8sHHHHIIII", b"EMURVID1", width, height, fps, 0, frames, frame_bytes, 0, 0)
        with open(os.path.join(out, f"{name}.emv"), "wb") as handle:
            handle.write(header + raw[:frames * frame_bytes])
        print(f"{name}.emv: {frames} frames, {len(raw) / 1e6:.1f} MB")

main()
