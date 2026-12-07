#!/usr/bin/env python3
"""UniXNU's make-macos-data-seed.py with the gts8wifi session settings added to the seed.

Run it from the UniXNU checkout with the same arguments as make-macos-data-seed.py (as root), plus the gts8 options below:

    printf '%s' '{"name": "...", "password": "...", "real_name": "..."}' \\
      | sudo python3 ../device/scripts/make-gts8-data-seed.py OS OUTPUT --gib N --skip-setup --user-stdin [--auto-login] \\
          [--lock-screen | --no-lock-screen] [--idle-minutes N] [--language ko] [--region ko_KR]

The account (short name, full name, password) is the builder's own: give it on standard input (--user-stdin), never in the
arguments. The password is only hashed into the directory record (SALTED-SHA512-PBKDF2); --auto-login also writes
/private/etc/kcpassword, the obfuscated copy loginwindow needs to log in by itself. This script never prints either.

With --user, right after the seed script makes the user's home (its links are made by then, so everything here stays a real
file), this adds:

  * the screen lock: --lock-screen (the default) asks for the password at once when the display wakes from sleep or the screen
    saver ends (com.apple.screensaver askForPassword 1, askForPasswordDelay 0); --no-lock-screen never asks (the touch-only
    seeds before the USB keyboard worked). Written as managed preferences for the user and the computer (as an MDM profile, which
    System Settings shows and obeys), in the user's own preferences, and by a login agent that writes the user's values again in
    the ByHost domain (its file name holds the hardware UUID, unknown here). The login window never starts a screen saver;
  * --idle-minutes N (default 0 = never): the screen saver starts and the display sleeps after N idle minutes, so the lock comes
    without pressing the power button; 0 keeps the display on until it is put to sleep;
  * the Accessibility Keyboard: com.apple.universalaccess virtualKeyboardOnOff in the user's preferences, the computer's and
    root's (where the login window's accessibility options are looked for), so the password can be typed by touch at the login
    window and the lock screen;
  * no system sleep (and no display sleep unless --idle-minutes): com.apple.PowerManagement timers, and a boot daemon that runs
    pmset;
  * --language / --region (optional): AppleLanguages and AppleLocale for the computer (login window) and the user.
"""
import argparse
import importlib.util
import os
from pathlib import Path
import plistlib
import re
import sys

SEED_SCRIPT = Path.cwd() / 'scripts/make-macos-data-seed.py'
UID, GID = 501, 20
LABEL = 'com.unixnu.gts8'

UNIVERSALACCESS = {'virtualKeyboardOnOff': True}
OPTIONS = argparse.Namespace(lock_screen=True, idle_minutes=0, language=None, region=None)


def screensaver(managed):
    ask, idle = (1 if OPTIONS.lock_screen else 0), OPTIONS.idle_minutes * 60
    values = {'askForPassword': bool(ask) if managed else ask, 'askForPasswordDelay': 0, 'idleTime': idle}
    if managed:
        values['loginWindowIdleTime'] = 0
    return values


def power():
    minutes = OPTIONS.idle_minutes
    return {'Display Sleep Timer': minutes, 'System Sleep Timer': 0, 'Disk Sleep Timer': 0}


def session_agent():
    ask, idle = (1 if OPTIONS.lock_screen else 0), OPTIONS.idle_minutes * 60
    lines = ['set +e']
    for host in ('', '-currentHost '):
        lines += [f'defaults {host}write com.apple.screensaver askForPassword -int {ask}',
                  f'defaults {host}write com.apple.screensaver askForPasswordDelay -int 0',
                  f'defaults {host}write com.apple.screensaver idleTime -int {idle}']
    return '\n'.join(lines + ['exit 0', ''])


def pmset_daemon():
    return (f'/usr/bin/pmset -a displaysleep {OPTIONS.idle_minutes} sleep 0 disksleep 0; /usr/bin/pmset -a lessbright 0; '
            'exit 0')


def merge_plist(path, values, uid=0, gid=0, mode=0o644, fmt=plistlib.FMT_BINARY):
    """Add values to a preferences file (made if missing), as cfprefsd would keep it."""
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_symlink():
        path.unlink()
    prefs = plistlib.loads(path.read_bytes()) if path.is_file() else {}
    prefs.update(values)
    path.write_bytes(plistlib.dumps(prefs, fmt=fmt))
    os.chown(path, uid, gid)
    path.chmod(mode)
    print(f'gts8 seed: {path.name} in /{path.parent.relative_to(MOUNT[0])}: {", ".join(sorted(values))}', file=sys.stderr)


def job(label, script):
    return plistlib.dumps({'Label': label, 'ProgramArguments': ['/bin/sh', '-c', script], 'RunAtLoad': True},
                          fmt=plistlib.FMT_XML)


MOUNT = [None]


def add_extras(mount, name):
    MOUNT[0] = mount
    home = mount / 'Users' / name
    managed = mount / 'Library/Managed Preferences'
    # Screen lock and screen saver.
    managed.mkdir(parents=True, exist_ok=True)
    (managed / name).mkdir(exist_ok=True)
    os.chown(managed / name, 0, 0)
    (managed / name).chmod(0o755)
    merge_plist(managed / name / 'com.apple.screensaver.plist', screensaver(True), fmt=plistlib.FMT_XML)
    merge_plist(managed / 'com.apple.screensaver.plist', screensaver(True), fmt=plistlib.FMT_XML)
    merge_plist(home / 'Library/Preferences/com.apple.screensaver.plist', screensaver(False), UID, GID, 0o600)
    merge_plist(mount / 'Library/Preferences/com.apple.screensaver.plist', {'loginWindowIdleTime': 0, 'idleTime': 0})
    # Accessibility Keyboard: the user's session, the computer and root (login window).
    merge_plist(home / 'Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS, UID, GID, 0o600)
    merge_plist(mount / 'Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS)
    merge_plist(mount / 'private/var/root/Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS, mode=0o600)
    # Energy: no system sleep; the display sleeps only with --idle-minutes.
    merge_plist(mount / 'Library/Preferences/com.apple.PowerManagement.plist',
                {'AC Power': power(), 'Battery Power': power()})
    # Language and region, when the builder chose them: the login window reads the computer's, the session the user's.
    region = {}
    if OPTIONS.language:
        region['AppleLanguages'] = [OPTIONS.language]
    if OPTIONS.region:
        region['AppleLocale'] = OPTIONS.region
    if region:
        merge_plist(mount / 'Library/Preferences/.GlobalPreferences.plist', region)
        merge_plist(home / 'Library/Preferences/.GlobalPreferences.plist', region, UID, GID, 0o600)
    for directory, label, script in (('Library/LaunchAgents', LABEL + '.session-defaults', session_agent()),
                                     ('Library/LaunchDaemons', LABEL + '.pmset', pmset_daemon())):
        path = mount / directory / (label + '.plist')
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.is_symlink():
            path.unlink()
        path.write_bytes(job(label, script))
        os.chown(path, 0, 0)
        path.chmod(0o644)
        print(f'gts8 seed: /{directory}/{path.name}', file=sys.stderr)
    print(f'gts8 seed: account {name}, screen lock {"on (password at once on wake)" if OPTIONS.lock_screen else "off"}, '
          f'idle lock {f"{OPTIONS.idle_minutes} min" if OPTIONS.idle_minutes else "never"}, language {OPTIONS.language or "-"}, region {OPTIONS.region or "-"}',
          file=sys.stderr)


def parse_gts8_options():
    """Take this script's own options out of sys.argv; the rest goes to make-macos-data-seed.py unchanged."""
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    lock = parser.add_mutually_exclusive_group()
    lock.add_argument('--lock-screen', dest='lock_screen', action='store_true', default=True)
    lock.add_argument('--no-lock-screen', dest='lock_screen', action='store_false')
    parser.add_argument('--idle-minutes', type=int, default=0)
    parser.add_argument('--language')
    parser.add_argument('--region')
    options, rest = parser.parse_known_args(sys.argv[1:])
    if not 0 <= options.idle_minutes <= 180:
        parser.error('--idle-minutes must be in 0..180')
    if options.language and not re.fullmatch(r'[a-z]{2,3}(-[A-Za-z0-9]{2,8})*', options.language):
        parser.error('--language: a language code such as ko, en or zh-Hans')
    if options.region and not re.fullmatch(r'[a-z]{2,3}_[A-Z]{2}', options.region):
        parser.error('--region: a locale such as ko_KR or en_US')
    vars(OPTIONS).update(vars(options))
    sys.argv[1:] = rest


def main():
    parse_gts8_options()
    spec = importlib.util.spec_from_file_location('make_macos_data_seed', SEED_SCRIPT)
    seed = importlib.util.module_from_spec(spec)
    sys.path.insert(0, str(SEED_SCRIPT.parent))
    spec.loader.exec_module(seed)
    add_home = seed.add_home

    def add_home_and_extras(template, mount, name, *rest, **kw):
        add_home(template, mount, name, *rest, **kw)
        add_extras(mount, name)

    seed.add_home = add_home_and_extras
    sys.argv[0] = str(SEED_SCRIPT)
    seed.main()


if __name__ == '__main__':
    main()
