#!/usr/bin/env python3
"""Fetches UniXNU's Ath12kWifi module at its pinned commit and the module's own pinned inputs (Linux, FreeBSD headers, wpa_supplicant).

Usage: fetch.py MODULE-DIRECTORY"""
import json
import subprocess
import sys
from pathlib import Path

MODULE_URL, MODULE_COMMIT = 'https://github.com/UniXNU/Ath12kWifi.git', '61c3fac122ccfdc54c4adc70eae93c545918928c'
module = Path(sys.argv[1]).resolve()


def git(*arguments):
    subprocess.run(['git', *map(str, arguments)], check=True)


if not (module / '.git').exists():
    git('clone', '-q', MODULE_URL, module)
git('-C', module, 'checkout', '-q', MODULE_COMMIT)
# The module names FreeBSD's headers by a branch that has moved on: the locked commit itself is fetched.
lock = json.loads((module / 'tools/source-lock.json').read_text())
for name in ('linux', 'freebsd'):
    source, directory = lock[name], module / 'deps' / name
    if not directory.exists():
        directory.mkdir(parents=True)
        git('-C', directory, 'init', '-q')
        git('-C', directory, 'remote', 'add', 'origin', source['url'])
        git('-C', directory, 'config', 'remote.origin.promisor', 'true')
        git('-C', directory, 'config', 'remote.origin.partialclonefilter', 'blob:none')
        git('-C', directory, 'sparse-checkout', 'set', '--no-cone', '--skip-checks', *source['paths'])
        git('-C', directory, 'fetch', '-q', '--depth', '1', '--filter=blob:none', 'origin', source['commit'])
        git('-C', directory, 'checkout', '-q', source['commit'])
subprocess.run(['bash', module / 'tools/fetch-sources.sh'], check=True)
