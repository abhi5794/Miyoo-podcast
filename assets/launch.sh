#!/bin/sh
cd "$(dirname "$0")" || exit 1
export LD_LIBRARY_PATH="$PWD/lib:/mnt/SDCARD/miyoo/lib:/mnt/SDCARD/.tmp_update/lib:/config/lib:/customer/lib:/lib:$LD_LIBRARY_PATH"
export SDL_AUDIODRIVER=dsp
LD_PRELOAD=/mnt/SDCARD/miyoo/lib/libpadsp.so ./podcasts > log.txt 2>&1
rm -f /tmp/stay_awake
