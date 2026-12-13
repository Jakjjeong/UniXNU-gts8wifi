# macOS on the Galaxy Tab S8 (SM-X700)

An experimental port of **macOS 27.3 (26C5035r)** to the **Samsung Galaxy Tab S8 Wi-Fi** (`gts8wifi`, Snapdragon 8 Gen 1 /
SM8450), built with [UniXNU](https://github.com/UniXNU). macOS runs directly on the tablet, not in an emulator or a virtual
machine app: the desktop, Finder, Safari and System Settings work, with touch, Wi-Fi, Bluetooth and USB devices.

> [!WARNING]
> **This is a hobby project and not a ready-to-flash ROM.** There is no image to download. You need an unlocked bootloader,
> TWRP, a Linux PC and the patience to build everything yourself. **Installing it erases everything on the tablet**, and it
> can overheat, crash or lose your files. You do this at your own risk.

## What works

Tested on one SM-X700 only.

| Feature | Status |
| --- | --- |
| Display (landscape), touch, GPU acceleration | Works. **Major speedup:** the Adreno GPU had been pinned at its minimum clock (~220 MHz); it now runs up to 818 MHz (`gpu-pin`), which makes the whole desktop much snappier. It's still a Metal-on-Adreno translation (no native driver), so not as fast as a real Mac, but a world apart from before |
| Reduced-resolution mode | **Experimental, not recommended.** `gts8-fb-scale=<50-99>` renders the desktop smaller and upscales it. Input feels snappier (less to draw), but the upscale forces a slow CPU copy that drops the frame rate (full res ~38 fps peak, 75% ~14, 50% ~18) and adds tearing/noise. Off by default; the fast GPU present path cannot resize, which is why it is slower |
| Brightness slider, volume and power buttons | Works |
| Wi-Fi | Networks are listed and joined in System Settings (2.4 and 5 GHz, tested with one WPA2 router). Has run over an hour without dropping. Now interrupt-driven (no more polling, ~10% of a core saved) |
| Bluetooth mouse and audio | Works. Earphones play music (A2DP); a call-audio (SCO) headset is not used |
| Storage (files survive a restart) | Works |
| Battery level, charging (5 V and 9 V USB PD) | Works. A charge-priority mode (`gts8-chg=3`) keeps charging at 9 V even while the board is warm from use (the charger-IC and battery limits still apply), so the battery no longer drains while plugged in |
| USB hub, keyboard, MIDI keyboards, FAT32 sticks | Works |
| USB audio interface (tested: SSL 2 MKII) | Mostly works; playback sometimes fails to start and needs a second try |
| Built-in speakers | Works, with a low volume limit. **Samsung's speaker protection is not running** |
| CPU | The four small cores (up to 1.57 GHz) and the three big A710 cores (up to ~2 GHz) run under a temperature cap: the big cores switch on below 50 °C and off at 52 °C. The X2 prime core stays off |
| USB tethering from an Android phone | **Experimental**, and off while Wi-Fi is built in. It can stall after plugging in. Tested only with a Galaxy S25 (Android 17) |
| Video | No hardware decoding: YouTube stutters even at 360p |
| Cameras | **New:** rear (with autofocus) and front work as normal macOS cameras, 960x720 at 30 fps, one at a time (tested in Firefox). Photo Booth does not open yet. See `docs/macos-camera.md` |
| Microphones, sleep | Do not work |
| Signing in to an Apple Account (App Store, iCloud) | Does not work. The network and clock are fine and Apple's servers are reached, but the sign-in needs device attestation from a Secure Enclave, which this tablet does not have |
| Apps with Apple's DRM, such as Music | Do not work |

The first 10 to 15 minutes after a restart are slow, because macOS does a lot of work in the background.

Because the App Store cannot sign in, apps are installed from `.dmg` or `.pkg` files downloaded from each developer's own site. Pick the Apple Silicon (arm64) build; Intel-only apps do not run.

## Tips

- **Date and time:** keep *Set time and date automatically* on, and pick your time zone by hand (System Settings › General › Date & Time, or `sudo systemsetup -settimezone Asia/Seoul`). The tablet has no clock macOS can read yet, so every boot starts up to a day behind until the network time arrives (about a minute after Wi-Fi connects). A time set by hand is forgotten at the next restart, and a wrong clock makes websites and sign-ins fail with certificate errors. Automatic time zone does not work, because Location Services does not.
- **Memory:** macOS gets about 4.5 GB of the tablet's RAM. Running several heavy apps at once (a DAW, Splice, a browser) fills it; macOS then starts compressing memory and closing background processes, and logins or live connections inside apps drop. Close what you are not using.

## Please do not

- **install macOS updates.** The port is made for exactly this build; turn automatic updates off.
- **turn on FileVault or Lockdown Mode.** Neither has been tested, and FileVault could cost you your data.
- leave the tablet charging unattended or on something soft. It gets warm.

## What is in this repository

Drivers, kernel patches and build scripts for this tablet. **It contains no macOS and no Samsung or Qualcomm firmware**, and
neither may be redistributed: you download macOS from Apple and take the firmware from your own tablet. Please do not
publish built boot images either, since they contain both.

| Path | Contents |
| --- | --- |
| `package/` | The tablet's drivers: USB, battery and charging, speakers, backlight, buttons, touch, Wi-Fi, tethering, cameras |
| `tools/camera/` | The macOS camera extension and a camera test |
| `drivers/Ath11kWifi/` | Builds Linux's ath11k driver for XNU from fetched sources |
| `patches/` | Changes to XNU and UniXNU |
| `scripts/` | Build, packaging and test scripts |
| `board.toml`, `configs/`, `dts/` | The board's configuration |
| `docs/macos-data-seed.md` | Making the macOS account and data volume |
| `docs/macos-wifi.md` | How Wi-Fi works and how to build it in |
| `docs/macos-camera.md` | How the cameras work and how to build them in |
| `.github/workflows/` | The parts that must be built on a Mac runner |

## Building

There is no complete step-by-step guide yet. In short: the kernel, the graphics runtime and the data volume are built by the
GitHub workflows in your own fork, with your own secrets (Wi-Fi has one more, see `docs/macos-wifi.md`); the boot image is then put together on a Linux PC with
UniXNU and written to the `boot` partition from TWRP.

## Credits

This port stands on [UniXNU](https://github.com/UniXNU) and its device ports, above all the Xiaomi 12 port
([UniXNU-cupid](https://github.com/obaosp/UniXNU-cupid)), which this repository started from, and the Xiaomi ports whose
audio, storage, display and network code it reuses. Wi-Fi is Linux's ath11k, mac80211 and cfg80211 on UniXNU's
[Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) module, with wpa_supplicant. The firmware side uses [Mu-Silicium](https://github.com/Project-Silicium/Mu-Silicium). Hardware details come from mainline Linux
and from the kernel source Samsung publishes. Much of the code was written with Claude.

## License

Each source file names its license in an SPDX line: mostly BSD-2-Clause-Patent (see `LICENSE`) and MIT; `package/Gts8QbtBoot.c`
is GPL-2.0-only. The Linux sources that the Wi-Fi build fetches are partly GPL-2.0, one more reason not to publish built kernels. Files without such a line that came from other projects stay under their authors' terms.

Not affiliated with Apple, Samsung or Qualcomm. macOS is a trademark of Apple Inc.
