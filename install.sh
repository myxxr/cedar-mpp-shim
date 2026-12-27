#!/bin/sh
# Install the fake Rockchip MPP runtime for Allwinner A733 and wire it into Jellyfin.
# Run on the board (Orange Pi 4 Pro, Ubuntu 26.04 / kernel 6.6.98-sun60iw2) as root.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)

if [ "$(id -u)" != "0" ]; then
    echo "please run as root (sudo sh install.sh)" >&2
    exit 1
fi

# 1. install shim + sources
mkdir -p /opt/cedar-mpp-shim/include /opt/cedar-mpp-shim/cedar_inc /opt/cedar-mpp-shim/src
cp "$HERE/librockchip_mpp.so.1" /opt/cedar-mpp-shim/
cp "$HERE/src/shim.c" /opt/cedar-mpp-shim/src/
cp "$HERE/include/"*.h /opt/cedar-mpp-shim/include/
cp "$HERE/cedar_inc/"*.h /opt/cedar-mpp-shim/cedar_inc/
cp "$HERE/ffmpeg" /opt/cedar-mpp-shim/ffmpeg
cp "$HERE/build.sh" /opt/cedar-mpp-shim/build.sh
chmod 755 /opt/cedar-mpp-shim/ffmpeg /opt/cedar-mpp-shim/build.sh

# 2. device permissions (dma_heap / cedar_dev) for the jellyfin service user
printf 'KERNEL=="dma_heap*", MODE="0666"\nKERNEL=="cedar_dev*", MODE="0666"\n' \
    > /etc/udev/rules.d/60-cedar-mpp-shim.rules
udevadm control --reload-rules || true
udevadm trigger --subsystem-match=dma_heap 2>/dev/null || true
chmod 666 /dev/dma_heap/* /dev/cedar_dev* 2>/dev/null || true

# 3. Jellyfin: use the wrapper as FFmpeg binary (Jellyfin 12 takes --ffmpeg=)
if [ -f /etc/default/jellyfin ]; then
    sed -i 's#^JELLYFIN_FFMPEG_OPT=.*#JELLYFIN_FFMPEG_OPT="--ffmpeg=/opt/cedar-mpp-shim/ffmpeg"#' /etc/default/jellyfin
    # keep jemalloc only in the server process; the wrapper preloads the shim for ffmpeg
    sed -i 's#^LD_PRELOAD=/usr/lib/jellyfin/libjemalloc.so.*#LD_PRELOAD=/usr/lib/jellyfin/libjemalloc.so#' /etc/default/jellyfin
fi

# 4. Jellyfin encoding options: RKMPP, hw encode + hw decode (h264/hevc 8-bit)
if [ -f /etc/jellyfin/encoding.xml ]; then
    python3 - <<'PY'
import re
p = '/etc/jellyfin/encoding.xml'
s = open(p, encoding='utf-8').read()
s = re.sub(r'<HardwareAccelerationType>.*?</HardwareAccelerationType>',
           '<HardwareAccelerationType>rkmpp</HardwareAccelerationType>', s)
s = re.sub(r'<EnableHardwareEncoding>.*?</EnableHardwareEncoding>',
           '<EnableHardwareEncoding>true</EnableHardwareEncoding>', s)
s = re.sub(r'<EnableDecodingColorDepth10Hevc>.*?</EnableDecodingColorDepth10Hevc>',
           '<EnableDecodingColorDepth10Hevc>false</EnableDecodingColorDepth10Hevc>', s)
s = re.sub(r'<HardwareDecodingCodecs>.*?</HardwareDecodingCodecs>|<HardwareDecodingCodecs\s*/>',
           '<HardwareDecodingCodecs>\n    <string>h264</string>\n    <string>hevc</string>\n  </HardwareDecodingCodecs>',
           s, flags=re.S)
open(p, 'w', encoding='utf-8').write(s)
PY
fi

systemctl restart jellyfin 2>/dev/null || true
echo "installed. check: journalctl -u jellyfin | grep -E 'FFmpeg:|hwaccel types'"
