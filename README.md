# Realme 10 4G • doki

Experimental Evolution X 17 bring-up for the Realme 10 4G (RMX3630, RE8DDCL1)
with MediaTek MT6789 and a 6.18.32 Android GKI. The development images booted on
an 8 GB handset. A signed target-files package was built. Final OTA installation
and upgrades still need device testing.

## Repositories

All Bootloop Bakery projects in this set use the `evolution-17.0` branch.

| Checkout path | Project |
| --- | --- |
| `device/realme/doki` | [Device configuration and SELinux policy](https://github.com/BootloopBakery/android_device_realme_doki) |
| `device/realme/doki-kernel` | [Kernel image, DTB, DTBO and prebuilt modules](https://github.com/BootloopBakery/android_device_realme_doki-kernel) |
| `vendor/realme/doki` | [Proprietary vendor files](https://github.com/BootloopBakery/proprietary_vendor_realme_doki) |
| `hardware/dolby` | [Dolby DMS and DAP](https://github.com/BootloopBakery/hardware_dolby) |
| `packages/apps/LunarisDolby` | [Dolby settings app](https://github.com/BootloopBakery/packages_apps_LunarisDolby) |
| `common/mindone` in the kernel workspace | [Module sources and device trees](https://github.com/BootloopBakery/android_kernel_realme_doki-modules) |

## Build inputs

From an initialized [Evolution X](https://github.com/Evolution-X/manifest) Android 17
checkout, add the [local manifest](trees/local_manifest.xml). It selects the five
ROM projects and their MediaTek dependencies. Android builds use the prebuilt
kernel tree.

```sh
mkdir -p .repo/local_manifests
curl -fL https://raw.githubusercontent.com/BootloopBakery/doki/evolution-17.0/trees/local_manifest.xml -o .repo/local_manifests/doki.xml
repo sync -c -j8
```

Check the [Bluetooth close parameter](patches/0001-hardware-mediatek-bt-pass-close-param.patch)
in `hardware/mediatek` and the [AVC profile fallback](patches/frameworks-base-MediaCodecInfo-avc-no-profile-level.patch)
in `frameworks/base` against your platform revision. The device, driver and Dolby
patches document changes already present in the linked trees. Applying the whole
patch directory would duplicate them.

```sh
source build/envsetup.sh
lunch lineage_doki-cp2a-userdebug
m target-files-package otatools-package
```

The local manifest follows branches. Exact platform revisions from the original
build workspace are unavailable. [Signing tools](release/doki) include a read-only
target-files check, the [public fingerprints](release/doki/public/fingerprints.txt)
and [stock vendor patch evidence](release/doki/stock-vendor.txt).

## Hardware checks

- The panel resumed after locking. Restoring the MT6789 DSI transmit buffer removed the noisy stripe at the bottom edge.
- Aperture's rear lens selector opened the auxiliary sensor. The [Doki Camera app](patches/doki-camera/app) also previewed mono and paired rear streams.
- Camera2 exercised all six AW36518 flashlight levels. The default level is 3.
- [Dolby](patches/doki-dolby) playback and the scoped scenario property were tested with enforcing SELinux.
- [ART heap selection](patches/doki-memory) covers 4, 6 and 8 GB profiles. The lower-memory profiles were tested on the host.

## Experiments

[Experiments](experiments) contains the reverted Aperture UI, experimental
dual-output audio and an old adb development patch. The earpiece stayed faint
during the dual-output test. The ROM uses stock speaker routing.
[Kernel notes and board files](kernel) preserve earlier bring-up work.
Use the module source repository above for the latest display and sensor drivers.
