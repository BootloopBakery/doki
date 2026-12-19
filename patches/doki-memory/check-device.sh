#!/system/bin/sh
# Run after boot with adb shell sh < check-device.sh. No root or writes needed.
set -eu
bad=0
expect() {
    actual=$(getprop "$1")
    if [ "$actual" != "$2" ]; then
        printf 'FAIL %s expected %s, got %s\n' "$1" "$2" "$actual"
        bad=1
    else
        printf 'OK %s=%s\n' "$1" "$actual"
    fi
}
expect sys.boot_completed 1
kb=$(awk '/^MemTotal:/ {print $2; exit}' /proc/meminfo)
case "$kb" in ''|*[!0-9]*) echo "MemTotal unavailable"; exit 1 ;; esac
printf 'Usable RAM %s KiB\n' "$kb"
if [ "$kb" -lt 2097152 ]; then
    echo "Unexpected memory capacity for RMX3630"
    exit 1
elif [ "$kb" -lt 5242880 ]; then
    set -- 12m 0.6 16m 2
elif [ "$kb" -lt 7340032 ]; then
    set -- 16m 0.5 32m 2
else
    set -- 24m 0.46 48m 3
fi
expect dalvik.vm.heapstartsize "$1"
expect dalvik.vm.heaptargetutilization "$2"
expect dalvik.vm.heapmaxfree "$3"
expect dalvik.vm.usap_pool_size_max "$4"
expect dalvik.vm.heapminfree 8m
expect dalvik.vm.heapgrowthlimit 256m
expect dalvik.vm.heapsize 512m
expect ro.lmk.use_psi true
expect ro.lmk.use_minfree_levels false
if [ "$(getprop ro.config.low_ram)" = true ]; then echo "Unexpected Android low RAM mode"; bad=1; fi
# /proc/swaps reports usable swap, excluding the header page.
if [ -r /proc/swaps ]; then
    awk -v total="$kb" '/\/zram0[[:space:]]/ {pct=$3*100/total; printf "ZRAM %.1f%% of MemTotal, %s KiB used\n",pct,$4; found=(pct>54.9 && pct<55.1)}
        END {if(!found) {print "Check ZRAM configuration";exit 1}}' /proc/swaps || bad=1
fi
if [ -r /proc/pressure/memory ]; then cat /proc/pressure/memory; fi
exit "$bad"
