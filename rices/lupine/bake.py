#!/usr/bin/env python3
"""Bakes Lupine assets: the halftone wolf animation drawn on empty workspaces.

Usage: bake.py OUT_DIR   -> OUT_DIR/wolf.dots  (EDOT halftone frames, see wolf.py)
"""
import os
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
out = sys.argv[1]
os.makedirs(out, exist_ok=True)
subprocess.check_call([sys.executable, os.path.join(here, "wolf.py"), "--dots",
                       os.path.join(out, "wolf.dots"), "112", "12"])
