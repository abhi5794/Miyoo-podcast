#!/bin/sh
cd "$(dirname "$0")" || exit 1
export LD_LIBRARY_PATH="$PWD/lib:/mnt/SDCARD/miyoo/lib:/mnt/SDCARD/.tmp_update/lib:/config/lib:/customer/lib:/lib:$LD_LIBRARY_PATH"
export SDL_AUDIODRIVER=dsp
LD_PRELOAD=/mnt/SDCARD/miyoo/lib/libpadsp.so ./podcasts > log.txt 2>&1
rm -f /tmp/stay_awake
# If the app was killed while the CPU clock was lowered, put it back.
if [ -f /tmp/podcasts_cpu ]; then
    read -r mhz governor < /tmp/podcasts_cpu
    [ -n "$mhz" ] && cpuclock "$mhz" > /dev/null 2>&1
    [ -n "$governor" ] && echo "$governor" > /sys/devices/system/cpu/cpufreq/policy0/scaling_governor
    rm -f /tmp/podcasts_cpu
fi
