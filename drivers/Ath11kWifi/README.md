# Ath11kWifi

Wi-Fi 6E chip WCN6855 / QCA6490 of the Galaxy Tab S8: Linux's ath11k, mac80211 and cfg80211 on XNU. UniXNU's
[Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) module (for WCN7850) provides everything around the driver; `setup.py` changes a
checkout of it so that it builds ath11k from the same pinned Linux tree. `scripts/build-gts8-wifi.py` fetches both at build time;
`package/Gts8WifiStack.cpp` is the board's side. Firmware is the tablet's own and is never part of this repository.
