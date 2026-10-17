#!/usr/bin/env python3
"""Bakes the kernel boot splash's ASCII wolf (kernel/assets/wolf.txt).

The wolf itself has one generator, rices/lupine/wolf.py, shared with Lupine's
halftone wolf; this wrapper only runs its ASCII output.

Usage: bake_wolf.py OUT.txt COLS ROWS FRAMES [--preview OUT.png]
   e.g. bake_wolf.py kernel/assets/wolf.txt 78 20 8
"""
import os
import runpy
import sys

here = os.path.dirname(os.path.abspath(__file__))
sys.argv[0] = os.path.join(here, "..", "rices", "lupine", "wolf.py")
runpy.run_path(sys.argv[0], run_name="__main__")
