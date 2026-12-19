#!/system/bin/sh
# Apply only to the tested RMX3630 build. Updated vendor images are left alone.
set -eu
cd "${0%/*}"
provider=/vendor/lib64/hw/mt6789/android.hardware.camera.provider@2.6-impl-mediatek.so
module=/vendor_dlkm/lib/modules/imgsensor_isp6s.ko
matches() {
    [ "$(sha256sum "$1" | cut -d' ' -f1)" = "$2" ]
}
matches "$provider" 196a20dffc1d2814dd5e048b88dc76015e53ce3afa16a62d64c34687fab41767 || exit 0
matches "$module" 05ca29c581d5e752a29a807a9f0ab79ee3e43351c333010e9dfcab03369260ff || exit 0
matches provider.so a3af11f9cff402f80a67c0ed17d55a7b2c1d52d8e7e9f2c2102cbf654bd2e797 || exit 0
/system/bin/chcon u:object_r:vendor_file:s0 provider.so
/system/bin/mount --bind "$PWD/provider.so" "$provider"
