#!/usr/bin/env python3
"""Host tests of the speaker graph's DSP packets (package/tests/gts8_audioreach_host.c). Model tests only; no device."""
import subprocess
import tempfile
from pathlib import Path

PACKAGE = Path(__file__).resolve().parents[1] / 'package'
with tempfile.TemporaryDirectory() as tmp:
    exe = Path(tmp) / 'test'
    subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-O1', '-g', '-fsanitize=undefined', '-fno-sanitize-recover',
                    *(str(PACKAGE / n) for n in ('tests/gts8_audioreach_host.c', 'ShengGpr.c', 'Gts8AudioReach.c')), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
