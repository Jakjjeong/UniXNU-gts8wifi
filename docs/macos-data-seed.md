# macOS Data seed: your own account

The macOS Data volume starts from a *seed* (`data.dbr`, a packed 84 GiB APFS container). The seed holds the only
macOS account, Setup Assistant marked done, and the Galaxy Tab S8 session settings. Each builder makes their own seed
from Apple's own download on a GitHub macOS runner (`.github/workflows/macos-roots.yml`). Nothing Apple made is in
this repository: the runner downloads the IPSW, and the seed leaves the runner only encrypted with your `ARTIFACT_KEY`.

## 1. Choose the account before building

| What | Where | Default |
| --- | --- | --- |
| Password | Secret `UNIXNU_ACCOUNT_PASSWORD` (required) | none: the build stops without it |
| Artifact key | Secret `ARTIFACT_KEY` (required; any long random string you keep locally) | none |
| Short name | Workflow input `account_name` (login name and `/Users/<name>`; lowercase letters, digits, `_`, `-`) | `admin` |
| Full name | Workflow input `full_name` | the short name |
| Automatic login | Workflow input `auto_login` | off |
| Screen lock | Workflow input `lock_screen`: password at once when the display wakes | on |
| Idle lock | Workflow input `idle_minutes`: screen saver and display sleep after N idle minutes (0 = never) | 0 |
| Language / region | Workflow inputs `language` (`ko`, `en`, ...) and `region` (`ko_KR`, `en_US`, ...) | OS default (English) |

Set the secrets in your fork on GitHub: **Settings > Secrets and variables > Actions > New repository secret**.
GitHub never shows a secret again, so keep the password where you keep passwords.

The password exists only in the secret. The workflow masks it, hands it to the seed script on standard input (never
in arguments, files or the log), and the seed holds only its salted PBKDF2 hash. The one exception is `auto_login`:
macOS needs `/private/etc/kcpassword`, a reversible copy, to log in by itself, so with `auto_login` on the seed
(encrypted artifact, and later your own device) carries that copy. Leave it off unless you want an unattended boot.

With `auto_login` off the login window asks for the password at every boot. With `lock_screen` on, the screen locks
when the display sleeps (power button), when the screen saver starts and from Lock Screen in the Apple menu, and
asks for the password at once. Type it on a USB keyboard or the Accessibility Keyboard, which the seed turns on for
the login window and the session. The same password is the one `sudo` asks for.

## 2. Build the seed

```sh
gh workflow run macos-roots.yml -R <you>/UniXNU-gts8wifi \
  -f roots=false -f seed=true \
  -f account_name=kim -f full_name="Kim" \
  -f auto_login=false -f lock_screen=true -f idle_minutes=0 \
  -f language=ko -f region=ko_KR
```

## 3. Download and decrypt

```sh
gh run download <run-id> -R <you>/UniXNU-gts8wifi -n gts8wifi-macos-roots -D ~/ipsw/mac27/seed3
openssl enc -d -aes-256-cbc -pbkdf2 -iter 200000 -pass file:<your ARTIFACT_KEY file> \
  -in ~/ipsw/mac27/seed3/data-seed.tgz.enc | tar -xzf - -C ~/ipsw/mac27/seed3
(cd ~/ipsw/mac27/seed3 && sha256sum -c data.dbr.sha256)
```

## 4. Use it

Build the payload with `--data-ramdisk ~/ipsw/mac27/seed3/data.dbr` (and the board's usual `data-persist=2`).

A new seed does not take over an existing Data store by itself: the store remembers the SHA-256 of its seed, and a boot
with another seed leaves the store untouched ("kept") and runs with Data in memory only. To start using the new seed,
boot **once** with `data-reset=1` added to the kernel arguments. That **erases the old Data** (every file and setting
made on the device) and starts a fresh store from the new seed. Then remove `data-reset=1` again: every later boot with
it would erase Data again.

The store's place on userdata depends only on the seed's size (`DATA_GIB`, 84) and `log-reserve` (default 1024 MiB): it
ends below the reserve that holds the Wi-Fi firmware table (the last 512 MiB) and the log. Keep `DATA_GIB` at 84 so a new
seed takes the same window.

## Wrong or forgotten password

There is no recovery: make a new seed with the right secret and adopt it with `data-reset=1` (Data is erased again).
Until then, a payload built with an older seed you can log in to still boots (its Data runs in memory only).
