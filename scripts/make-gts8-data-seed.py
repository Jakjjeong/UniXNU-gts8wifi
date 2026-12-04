#!/usr/bin/env python3
"""UniXNU's make-macos-data-seed.py with the gts8wifi touch-only session settings added to the seed.

Run it from the UniXNU checkout with the same arguments as make-macos-data-seed.py (as root):

    sudo python3 ../device/scripts/make-gts8-data-seed.py OS OUTPUT --gib N --skip-setup --user-stdin --auto-login ...

The Galaxy Tab S8 has no keyboard yet (touch acts as a pointer), so a session that locks cannot be unlocked. With --user, right
after the seed script makes the user's home (its links are made by then, so everything here stays a real file), this adds:

  * no screen lock and no screen saver: com.apple.screensaver (askForPassword 0, askForPasswordDelay 0, idleTime 0) as managed
    preferences for the user and the computer, in the user's own preferences, and loginWindowIdleTime 0 for the login window;
    a login agent writes the user's values again, also in the ByHost domain (its file name holds the hardware UUID, unknown here);
  * the Accessibility Keyboard: com.apple.universalaccess virtualKeyboardOnOff in the user's preferences, the computer's and
    root's (where the login window's accessibility options are looked for);
  * no display or system sleep: com.apple.PowerManagement AC and battery timers 0, and a boot daemon that runs pmset.
"""
import importlib.util
import os
from pathlib import Path
import plistlib
import sys

SEED_SCRIPT = Path.cwd() / 'scripts/make-macos-data-seed.py'
UID, GID = 501, 20
LABEL = 'com.unixnu.gts8'

SCREENSAVER = {'askForPassword': 0, 'askForPasswordDelay': 0, 'idleTime': 0}
MANAGED_SCREENSAVER = {'askForPassword': False, 'askForPasswordDelay': 0, 'idleTime': 0, 'loginWindowIdleTime': 0}
UNIVERSALACCESS = {'virtualKeyboardOnOff': True}
POWER = {'Display Sleep Timer': 0, 'System Sleep Timer': 0, 'Disk Sleep Timer': 0}

SESSION_AGENT = f"""set +e
defaults write com.apple.screensaver askForPassword -int 0
defaults write com.apple.screensaver askForPasswordDelay -int 0
defaults write com.apple.screensaver idleTime -int 0
defaults -currentHost write com.apple.screensaver idleTime -int 0
defaults -currentHost write com.apple.screensaver askForPassword -int 0
defaults -currentHost write com.apple.screensaver askForPasswordDelay -int 0
exit 0
"""
PMSET_DAEMON = '/usr/bin/pmset -a displaysleep 0 sleep 0 disksleep 0; /usr/bin/pmset -a lessbright 0; exit 0'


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
    merge_plist(managed / name / 'com.apple.screensaver.plist', MANAGED_SCREENSAVER, fmt=plistlib.FMT_XML)
    merge_plist(managed / 'com.apple.screensaver.plist', MANAGED_SCREENSAVER, fmt=plistlib.FMT_XML)
    merge_plist(home / 'Library/Preferences/com.apple.screensaver.plist', SCREENSAVER, UID, GID, 0o600)
    merge_plist(mount / 'Library/Preferences/com.apple.screensaver.plist', {'loginWindowIdleTime': 0, 'idleTime': 0})
    # Accessibility Keyboard: the user's session, the computer and root (login window).
    merge_plist(home / 'Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS, UID, GID, 0o600)
    merge_plist(mount / 'Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS)
    merge_plist(mount / 'private/var/root/Library/Preferences/com.apple.universalaccess.plist', UNIVERSALACCESS, mode=0o600)
    # Energy: no display or system sleep.
    merge_plist(mount / 'Library/Preferences/com.apple.PowerManagement.plist',
                {'AC Power': POWER, 'Battery Power': dict(POWER)})
    for directory, label, script in (('Library/LaunchAgents', LABEL + '.session-defaults', SESSION_AGENT),
                                     ('Library/LaunchDaemons', LABEL + '.pmset', PMSET_DAEMON)):
        path = mount / directory / (label + '.plist')
        path.parent.mkdir(parents=True, exist_ok=True)
        if path.is_symlink():
            path.unlink()
        path.write_bytes(job(label, script))
        os.chown(path, 0, 0)
        path.chmod(0o644)
        print(f'gts8 seed: /{directory}/{path.name}', file=sys.stderr)


def main():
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
