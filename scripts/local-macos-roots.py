#!/usr/bin/env python3
"""Make the macOS root windows on the Linux build host, straight from Apple's IPSW (no CI download).

For each window of the profile: fetch the member with UniXNU's ranged IPSW reader, decrypt it with the ipsw tool (its
own AEA implementation; macOS aea is not needed), write the window's raw bytes as out/ipsw/<build>/<Window>.raw.dmg
(where UniXNU's Ipsw.disk_image finds them) and check them against the profile's [root] <window>_image_sha256.

usage: local-macos-roots.py [--os macos-27] [--ipsw-tool PATH]
"""
import argparse
import hashlib
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]
ROOT = (DEVICE / tomllib.loads((DEVICE / 'board.toml').read_text())['package']['unixnu']).resolve()
sys.path.insert(0, str(ROOT / 'scripts'))
from unixnu.cli import parser as cli_parser, prepare  # noqa: E402
from unixnu.config import Context  # noqa: E402
from unixnu.ipsw import Ipsw  # noqa: E402
from unixnu.userdata import disk_blocks, image_size  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--os', default='macos-27')
    parser.add_argument('--ipsw-tool', default=str(Path.home() / 'tools/ipsw/ipsw'))
    args = parser.parse_args()
    ctx = Context(cli_parser().parse_args(['build', 'kernel', '-D', str(DEVICE), '--os', args.os]))
    prepare(ctx, ['kernel'])
    source = Ipsw(ctx)
    for window in ctx.board['userdata']['windows']:
        name = window['name']
        raw = source.cache / f'{name}.raw.dmg'
        pin = ctx.board['root'][name.lower() + '_image_sha256']
        if raw.is_file():
            print(f'{name}: {raw} exists')
            continue
        member = source.extract(window['component'])
        print(f'{name}: {member} ({member.stat().st_size} bytes)', flush=True)
        plain = member
        work = None
        if member.suffix == '.aea':
            work = Path(tempfile.mkdtemp(prefix='aea-', dir=source.cache))
            subprocess.run([args.ipsw_tool, 'fw', 'aea', str(member), '-o', str(work)], check=True)
            found = [p for p in work.rglob('*') if p.is_file()]
            if len(found) != 1:
                raise SystemExit(f'{name}: expected one decrypted file, got {found}')
            plain = found[0]
        size = image_size(plain)
        digest = hashlib.sha256()
        partial = raw.with_suffix('.partial')
        with partial.open('wb') as out:
            for block in disk_blocks(plain, size):
                digest.update(block)
                out.write(block)
        if digest.hexdigest() != pin:
            partial.unlink()
            raise SystemExit(f'{name}: raw digest {digest.hexdigest()} differs from the profile {pin}')
        partial.rename(raw)
        print(f'{name}: {raw} {size} bytes, digest matches the profile', flush=True)
        if work:
            shutil.rmtree(work)
            member.unlink(missing_ok=True)


if __name__ == '__main__':
    main()
