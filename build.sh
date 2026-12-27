#!/bin/sh
# Rebuild the fake MPP runtime (run on the A733 board)
set -e
cd "$(dirname "$0")"
gcc -shared -fPIC -O2 -Wall -Wl,-soname,librockchip_mpp.so.1 -Iinclude -Icedar_inc -o librockchip_mpp.so.1 src/shim.c \
    -lvencoder -lvdecoder -lMemAdapter -lcdc_base -lVE -lvideoengine -lpthread -lm -ldl
echo "built: $(pwd)/librockchip_mpp.so.1"
