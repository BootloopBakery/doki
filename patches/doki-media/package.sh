#!/bin/bash
# Run with the path to the build directory (contains cameraserver and audio_device.xml).
set -euo pipefail
cd "${1:?pass the build directory}"
for id in doki_torch doki_dual_audio; do
    mkdir -p "$id"
    : > "$id/skip_mount"
    cat > "$id/post-fs-data.sh" <<'COMMON'
#!/system/bin/sh
set -eu
cd "${0%/*}"
matches() {
    [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]
}
COMMON
    if [ "$id" = doki_torch ]; then
        name="Doki flashlight levels"
        description="Six AW36518 brightness levels through Camera2. Requires the matching original camera service and LED driver."
        payload=cameraserver
        cat >> "$id/post-fs-data.sh" <<'TORCH'
target=/system/bin/cameraserver
led=/sys/devices/platform/soc/11017000.i2c/i2c-5/5-0063/leds/flashlight/brightness
matches "$target" 7ead28285acac479a9a3022137192cbb04263fd2d8f4a1d33907d3edf8d713b1 || exit 0
matches /vendor_dlkm/lib/modules/aw36518_flashlight.ko eafa7bf23938a10aa2347a409828bcd65dedfb6d8f4cb3ef8d4aab2fbc6d71be || exit 0
[ -f "$led" ] && [ "$(cat "${led%/*}/max_brightness")" = 255 ] || exit 0
matches cameraserver PAYLOAD_HASH || exit 0

# Android needs a labelled executable outside the nosuid data mount.
base=/dev/doki-torch-$$
mkdir -m 700 "$base"
trap '/system/bin/umount "$base" 2>/dev/null || :; rmdir "$base"' EXIT
/system/bin/mount -t tmpfs -o size=6m,nodev,mode=0700 tmpfs "$base"
cp cameraserver "$base/cameraserver"
chown 0:2000 "$base/cameraserver"
chmod 0755 "$base/cameraserver"
/system/bin/chcon u:object_r:cameraserver_exec:s0 "$base/cameraserver"
/system/bin/mount -o remount,ro,nodev "$base"
/system/bin/chcon u:object_r:sysfs_torch_file:s0 "$led"
/system/bin/chown cameraserver:camera "$led"
chmod 0600 "$led"
/system/bin/mount --bind "$base/cameraserver" "$target"
TORCH
    else
        name="Doki dual speaker output"
        description="Adds the earpiece to the common speaker route. Applies to speaker sounds beyond music."
        payload=audio_device.xml
        cat >> "$id/post-fs-data.sh" <<'AUDIO'
target=/odm/etc/audio/audio_device/audio_device.xml
matches "$target" 09a668a02743e428ae93a460357d2c9dc8bfef6320dffc566db8efad669418f4 || exit 0
matches /vendor/lib64/hw/audio.primary.mediatek.so 33803c36ed957ac8c2d45e0886c9fddf8281bc07e29469dab5966dadc3af685f || exit 0
matches audio_device.xml PAYLOAD_HASH || exit 0
chmod 0644 audio_device.xml
/system/bin/chcon u:object_r:vendor_configs_file:s0 audio_device.xml
/system/bin/mount --bind "$PWD/audio_device.xml" "$target"
AUDIO
    fi
    cp "$payload" "$id/"
    sed -i "s/PAYLOAD_HASH/$(sha256sum "$payload" | cut -d' ' -f1)/" "$id/post-fs-data.sh"
    cat > "$id/module.prop" <<PROP
id=$id
name=$name
version=1.0
versionCode=1
author=Doki
description=$description
PROP
    cat > "$id/customize.sh" <<'CUSTOMIZE'
# KernelSU defaults regular files to 0644 during installation.
set_perm "$MODPATH/post-fs-data.sh" 0 0 0755
CUSTOMIZE
    chmod 755 "$id/post-fs-data.sh"
    chmod 644 "$id/"{module.prop,skip_mount,"$payload"}
    sh -n "$id/post-fs-data.sh"
    (cd "$id" && python3 -m zipfile -c "../$id.zip" module.prop skip_mount customize.sh post-fs-data.sh "$payload")
done
