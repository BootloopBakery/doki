# Dolby audio on doki

This device runs the HIDL audio effects HAL. The integration uses DMS 2.0 and the software DAP effect from [hardware/dolby](https://github.com/Evolution-X-Devices/hardware_dolby/tree/cnb) with [LunarisDolby](https://github.com/Evolution-X-Devices/packages_apps_LunarisDolby/tree/cnb). It leaves the media codecs, video, DSP and speaker routes alone. The app takes over the audio control panel from MusicFX. It includes network support for optional app features.

## Reproduce the changes

The [Bootloop Bakery manifest](../../trees/local_manifest.xml) selects trees with these changes included. To reproduce the edits on the original upstream trees, first check out the [base revisions](revisions.txt). Apply the patches from the Android root with PATCHES pointing to this directory.

```bash
git -C hardware/dolby apply "$PATCHES/hardware.patch"
git -C packages/apps/LunarisDolby apply "$PATCHES/app.patch"
git -C device/realme/doki apply "$PATCHES/device.patch"
source build/envsetup.sh
lunch lineage_doki-cp2a-userdebug
m systemimage systemextimage vendorimage odmimage
```

Only the DMS service gets an explicit device rule to set the exact integer property `persist.vendor.audio.scenario`. Other MediaTek audio properties retain their existing policy.

The hardware patch isolates the bundled Xiaomi app in a private Soong namespace to avoid duplicate permission XML module names. The Lunaris patch uses the HIDL version of the effect switch. The device patch selects the packages, registers the effect and service and labels the private service data directory. ODM contains the compiled SELinux policy. Keep the four images together.

The display driver change is independent. See [the MT6789 patch](../mediatek_drm-mt6789-dsi-buffer.patch).
