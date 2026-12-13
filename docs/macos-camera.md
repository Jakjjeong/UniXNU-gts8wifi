# Cameras on macOS

Both cameras work as ordinary macOS cameras: apps list **Galaxy Tab S8 Rear Camera** and **Galaxy Tab S8 Front Camera** (tested
with Firefox). The rear one has autofocus. One camera runs at a time, at 960x720 and 30 frames a second, with automatic exposure
and white balance. SIP stays on.

## How it works

```
Hi-1337 sensor --MIPI CSI-2, 4 lanes--> CSIPHY1 (rear) / CSIPHY4 (front) --> CSID-lite0 (RDI0, RAW10)
  --> IFE-lite0 write master --> apps SMMU (own stage-1 context, 32-bit IOVA) --> memory
  --> kernel service Gts8Camera (auto exposure, autofocus, one frame at a time, shared buffer)
  --> camera extension "Galaxy Tab S8 Camera" (demosaic, white balance, gamma, 960x720 BGRA)
  --> CoreMediaIO --> apps
```

| Part | Where |
| --- | --- |
| Power, clocks, CCI, CSIPHY, CSID, IFE-lite, SMMU, the sensor, exposure and focus, the `Gts8Camera` service | `package/Gts8TouchProbe.cpp` (`gts8-cam=5`) |
| The camera extension and its launchd job | `tools/camera/extension/` |
| A test that saves one colour photo | `tools/camera/gts8-camtest.c` |
| Building both on a Mac runner | `.github/workflows/macos-camera.yml` |
| The sensor's register tables from your own tablet | `scripts/host/camera-addon.py` |

- **Sensors:** both are SK hynix Hi-1337 (13 MP), with identical register tables. The rear module has an EEPROM (factory
  calibration, at 0x58 on QUPv3 `i2c@988000`) and a DW9808 lens driver (0x0c on the same bus); the front one is fixed focus.
- **Clocks:** everything the sensor side needs runs from the 19.2 MHz crystal; the pipeline runs from camera PLL0 at 1200 MHz.
- **Memory:** macOS's RAM starts above 32 GiB and the write master's address is 32 bits wide, so the IFE streams get a stage-1
  translation context of their own in the apps SMMU.
- **The extension** is started the way macOS's own UVCAssistant is: a launchd daemon that `com.apple.cmio.registerassistantservice`
  launches through its matching event, signed with `com.apple.private.cmio.extension.configuration`. Its hash goes into the owner
  trust bundle, like the Wi-Fi service's.

## Building it in

1. The sensor's register tables are Samsung's and may not be redistributed. Take them from your own tablet, in TWRP:
   ```
   adb shell 'mkdir -p /mnt/vro && mount -o ro /dev/block/mapper/vendor /mnt/vro'
   adb pull /mnt/vro/lib64/camera/com.samsung.sensormodule.0_hynix_hi1337.bin
   adb shell 'umount /mnt/vro'
   ```
   and add them to your runtime addon:
   `scripts/host/camera-addon.py com.samsung.sensormodule.0_hynix_hi1337.bin runtime-addon-fw.bin runtime-addon-cam.bin`
2. Run the *macOS camera tools* workflow. Add its `bin`, `camera` and `jobs` directories to the addon with
   `scripts/host/addon-merge.py` (prefixes `bin`, `camera` and `Library/LaunchDaemons`), and both CDHashes (`signature.txt`,
   `extension-signature.txt`) to the owner trust bundle with `scripts/host/trust-add.py`.
3. Boot arguments: `gts8-cam=5`. The camera is powered only while an app uses it.

`gts8-cam=1` to `4` are the bring-up probes (EEPROM, sensor ID, packet counts, one raw frame into the kernel log) and stop there.

## Known problems

- **Photo Booth quits at launch** and **QuickTime's preview stops after the first frame**; Firefox shows live video. Not yet
  understood.
- In a dim room the image stays dark (the gain is already at its maximum at 30 fps).
- The demosaic works per 2x2 cell, so the detail is half the output resolution. The front image is not mirrored.
