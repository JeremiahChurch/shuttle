#!/usr/bin/env python3
"""Run the current stock USO fixture suite."""
import runpy
from pathlib import Path
runpy.run_path(str(Path(__file__).with_name('uso_browser_test.py')), run_name='__main__')
