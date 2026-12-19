# RAM profiles for Realme 10 4G

The same system image selects a profile once during second-stage init, before zygote starts. The selector uses kernel-reported total RAM and accounts for memory reserved by the platform. Current free RAM, storage capacity and swap do not affect selection.

| Usable RAM | Target device | Initial heap | Target utilization | Maximum heap slack | USAP pool cap |
|---|---|---:|---:|---:|---:|
| 2 to under 5 GiB | 4 GB | 12 MiB | 60% | 16 MiB | 2 |
| 5 to under 7 GiB | 6 GB | 16 MiB | 50% | 32 MiB | 2 |
| 7 GiB or more | 8 GB | 24 MiB | 46% | 48 MiB | 3 |

The smaller profiles use the corresponding values in Android 17's frameworks/native/build/phone-xhdpi-4096-dalvik-heap.mk and phone-xhdpi-6144-dalvik-heap.mk. The 8 GB profile keeps the existing ROM defaults. A failed query or a result below 2 GiB leaves those defaults untouched. Realme lists [4 and 8 GB models](https://www.realme.com/eu/realme-10/specs). The intermediate profile also accommodates 6 GB devices.

These are ART garbage collection targets. Smaller amounts of unused heap can reduce memory pressure but can also lead to more frequent collections. The USAP cap only applies when Android uses a pool of pre-forked processes, and device configuration can override it. The regular and large heap limits stay at 256 and 512 MiB. ZRAM already uses 55% of usable RAM with LZ4. LMKD continues using pressure stall information. This change leaves Android low-RAM mode, app features, camera buffers, swap policy and display behavior alone.

## Rebuild and test

The local checkout already has this change. For a fresh matching tree, apply [device.patch](device.patch) in device/realme/doki. The [Dolby changes](../doki-dolby/README.md) are separate. Evolution X must provide the libinit vendor_init_lib option and call vendor_load_properties during property initialization.

Run these from the root of a configured Android build checkout.

```sh
device/realme/doki/init/tests/run.sh
source build/envsetup.sh
lunch lineage_doki-cp2a-userdebug
m systemimage vendorimage odmimage
```

The host tests substitute the memory query and property sink to exercise the production selector and setter calls. For an on-device check after boot, run this command from this directory.

```sh
adb shell sh < check-device.sh
```

Compare the same workload before and after the change on each RAM size. Let boot activity settle, then switch between a browser with several tabs, Camera, a music player and a messaging app. Repeat the same sequence and check for reloads, missed frames, audio interruptions and failed camera launches. Compare the changes in the memory pressure totals over equal intervals. Verify the panel wakes and the chosen Dolby profile survives a reboot.

The development images use public Android test keys. Use private release signing keys for a public build and verify the actual signing certificates. Test a clean install and the intended upgrade path on real lower-memory units before claiming support. The profile tests alone do not measure app retention or latency.
