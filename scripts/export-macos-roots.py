#!/usr/bin/env python3
"""Export the macOS root windows (OS, SystemOS, App) of the selected profile for the build host, encrypted.

Runs on the macOS CI runner, which can open the IPSW's AEA-encrypted disk images. Each window's raw bytes (the same bytes
the root policy signs and userdata carries) are compressed with zstd and encrypted with the ARTIFACT_KEY environment
value (openssl aes-256-cbc, pbkdf2), split into parts under OUT. The build host decrypts them, checks each against the
profile's [root] <window>_image_sha256, signs the policies with the owner key and builds userdata. Nothing in OUT is
readable without the key: the repository and its artifacts are public.

usage: export-macos-roots.py OUT [--os macos-27]
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys
import tomllib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]
ROOT = (DEVICE / tomllib.loads((DEVICE / 'board.toml').read_text())['package']['unixnu']).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
from unixnu.cli import parser as cli_parser, prepare  # noqa: E402
from unixnu.config import Context  # noqa: E402
from unixnu.ipsw import Ipsw  # noqa: E402
from unixnu.userdata import disk_blocks, image_size  # noqa: E402

PART = 1900 * 1024 * 1024


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('out', type=Path)
    parser.add_argument('--os', default='macos-27')
    args = parser.parse_args()
    if not os.environ.get('ARTIFACT_KEY'):
        raise SystemExit('ARTIFACT_KEY is not set')
    args.out.mkdir(parents=True, exist_ok=True)
    ctx = Context(cli_parser().parse_args(['build', 'kernel', '-D', str(DEVICE), '--os', args.os]))
    prepare(ctx, ['kernel'])
    source = Ipsw(ctx)
    summary = []
    for window in ctx.board['userdata']['windows']:
        name = window['name']
        image = source.disk_image(window['component'])
        size = image_size(image)
        digest = hashlib.sha256()
        stem = args.out / f'{name}.raw.zst.enc'
        zstd = subprocess.Popen(['zstd', '-T0', '-6', '-q', '-c'], stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        enc = subprocess.Popen(['openssl', 'enc', '-aes-256-cbc', '-pbkdf2', '-iter', '200000', '-salt', '-pass', 'env:ARTIFACT_KEY'],
                               stdin=zstd.stdout, stdout=subprocess.PIPE)
        split = subprocess.Popen(['split', '-b', str(PART), '-a', '2', '-', str(stem) + '.part'], stdin=enc.stdout)
        zstd.stdout.close()
        enc.stdout.close()
        for block in disk_blocks(image, size):
            digest.update(block)
            zstd.stdin.write(block)
        zstd.stdin.close()
        for proc in (zstd, enc, split):
            if proc.wait():
                raise SystemExit(f'{name}: {proc.args[0]} failed')
        expected = ctx.board['root'].get(name.lower() + '_image_sha256')
        entry = dict(name=name, component=window['component'], bytes=size, sha256=digest.hexdigest(), expected=expected,
                     volume_uuid=ctx.board['root'].get(name.lower() + '_volume_uuid'),
                     parts=sorted(p.name for p in args.out.glob(stem.name + '.part*')))
        print(json.dumps(entry))
        if expected and expected != entry['sha256']:
            print(f'::warning::{name}: raw digest {entry["sha256"]} differs from the profile pin {expected}')
        summary.append(entry)
    (args.out / 'roots.json').write_text(json.dumps(summary, indent=2) + '\n')


if __name__ == '__main__':
    main()
