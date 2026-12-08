# Wi-Fi on macOS

The chip is a WCN6855 (QCA6490) on PCIe. Linux's ath11k, mac80211 and cfg80211 run in the kernel, on UniXNU's
[Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) module, and wpa_supplicant handles passwords in user space. macOS sees en0 as
its Wi-Fi interface, so networks are chosen in System Settings.

| Part | Where |
| --- | --- |
| Rails, PCIe link, firmware memory | `package/Gts8WifiProbe.cpp` |
| The driver's board side and the control for wpa_supplicant | `package/Gts8WifiStack.cpp` |
| macOS's Wi-Fi requests and the frames of en0 | `package/Gts8WifiNet.cpp`, `package/Gts8Ethernet.cpp` |
| Turning the module into one with ath11k | `drivers/Ath11kWifi/` |
| wpa_supplicant and the stand-in for daemons that cannot run here | `.github/workflows/macos-wifi-service.yml` |

## Building it in

1. The kernel workflow builds the driver. It fetches Linux and the module; neither is part of this repository.
2. Run the *macOS Wi-Fi service* workflow. It gives `bin/unixnu-wpa_supplicant` and `bin/unixnu-absentd`, signed ad hoc, with their
   CDHashes in `signature.txt` and `absent.json`.
3. Add these to the runtime addon with `scripts/host/addon-merge.py`:
   - `bin`: both programs. Without `unixnu-absentd` macOS's Wi-Fi service waits for `wifip2pd` for ever and no network is listed.
   - `etc/wifi`: `wpa_supplicant.conf` with the line `ap_scan=1`.
   - `Library/LaunchDaemons`: `org.unixnu.wifi.supplicant.plist`, which runs as root and is kept alive:
     `/private/var/ngpu/bin/unixnu-wpa_supplicant -Dsheng -ien0 -c/private/var/ngpu/etc/wifi/wpa_supplicant.conf -q -s`
   Do not repack the addon with another tool: its firmware entries must stay uncompressed.
4. Add both CDHashes to the owner trust bundle with `scripts/host/trust-add.py`.
5. Put the Wi-Fi firmware of your own tablet (`amss20.bin`, `m3.bin`, `regdb.bin`, `bdwlan.elf`, `bdwlang.elf` from its vendor partition)
   on the tablet with `scripts/host/pack-raw-firmware.py`. It may not be redistributed.
6. Boot arguments: `gts8-wifi=5 gts8-wifi-aon=3`. USB tethering is off then, because both use en0.

`gts8-wifi-scan=1` only lists networks in the kernel log, and `gts8-wifi-debug=<mask>` sets ath11k's debug classes.

## State

Seen on one tablet with one WPA2 router on 5 GHz: networks on 2.4 and 5 GHz are listed, joining works, and the link carried traffic for
eight and a half minutes without a drop. Long sessions, other routers, WPA3, joining again after a restart and the speed have not been
tested. The driver still polls the chip every millisecond, which costs about a tenth of a small core.
