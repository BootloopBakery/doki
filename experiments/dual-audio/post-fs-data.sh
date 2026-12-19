#!/system/bin/sh
set -eu
cd "${0%/*}"
matches() {
    [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]
}
target=/odm/etc/audio/audio_device/audio_device.xml
matches "$target" 09a668a02743e428ae93a460357d2c9dc8bfef6320dffc566db8efad669418f4 || exit 0
matches /vendor/lib64/hw/audio.primary.mediatek.so 33803c36ed957ac8c2d45e0886c9fddf8281bc07e29469dab5966dadc3af685f || exit 0
matches audio_device.xml f20420f5b5755e85434de420568fcce3e44046e872782af345c71c9ba943e12d || exit 0
chmod 0644 audio_device.xml
/system/bin/chcon u:object_r:vendor_configs_file:s0 audio_device.xml
/system/bin/mount --bind "$PWD/audio_device.xml" "$target"
