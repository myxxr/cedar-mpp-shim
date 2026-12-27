# cedar-mpp-shim

**在 Allwinner A733 上伪造 Rockchip MPP 用户态运行时（让 Jellyfin 以为在 RK3588 上）**

在香橙派 4 Pro（全志 A733）上提供一个与 `librockchip_mpp.so.1` 同 soname 的替身库，
把 jellyfin-ffmpeg 编译期写死的 `rkmpp` 硬件加速接到全志 CedarX 上：

- 编码：`h264_rkmpp` / `hevc_rkmpp` / `mjpeg_rkmpp` → `libvencoder`
- 解码：`h264_rkmpp` / `hevc_rkmpp`（`-hwaccel rkmpp`）→ `libvdecoder`
- **不修改 Jellyfin、jellyfin-ffmpeg 和 deb 内任何 `.so`**

## 原理

- jellyfin-ffmpeg 8.1.3（arm64）自带 `--enable-rkmpp --enable-rkrga`，内置 `librockchip_mpp.so.1`
  与 `librga.so.2`，可执行文件带绝对 `RPATH=/usr/lib/jellyfin-ffmpeg/lib`。
- glibc 2.43 下 RPATH 优先于 `LD_LIBRARY_PATH`，但 `LD_PRELOAD` 可覆盖符号；替身带同 soname
  （`-Wl,-soname,librockchip_mpp.so.1`），预加载后 deb 自带的 MPP 库完全不会被加载。
- 替身用 jellyfin-ffmpeg 构建时固定的 MPP 头文件（nyanmisaka/rk-mirrors commit 848b885）保证
  `MppApi` 结构体与枚举 ABI 一致，导出 ffmpeg 引用的全部 79 个 `mpp_*` 符号。
- A733 没有 RGA/OpenCL，所以 wrapper 在 `ffmpeg -hwaccels` / `-filters` / `-h filter=*opencl*` 时
  隐藏 OpenCL 能力，让 Jellyfin 选择「硬件解码 + 软件滤镜 + 硬件编码」链路，绕开 `rkrga` 滤镜。

## 目录

- `src/shim.c` — 替身实现（MPP API → libvencoder / libvdecoder）
- `include/` — 固定版本的 Rockchip MPP 头文件
- `cedar_inc/` — 板端 `/usr/include` 的全志 vencoder/vdecoder 头文件
- `build.sh` — 板端编译脚本
- `ffmpeg` — Jellyfin “FFmpeg” wrapper（preload 替身 + 隐藏 OpenCL 探测）
- `install.sh` — 安装到 `/opt/cedar-mpp-shim`、udev 规则、Jellyfin 配置（`--ffmpeg=` 与 encoding.xml）
- `librockchip_mpp.so.1` — 已编译产物（aarch64）

## 安装（板端）

```sh
sudo sh install.sh
```

做了什么：
1. `/opt/cedar-mpp-shim/` 放置替身库、源码与 wrapper
2. `/etc/udev/rules.d/60-cedar-mpp-shim.rules` 把 `/dev/dma_heap*`、`/dev/cedar_dev*` 设为 0666
3. `/etc/default/jellyfin` 的 `JELLYFIN_FFMPEG_OPT="--ffmpeg=/opt/cedar-mpp-shim/ffmpeg"`（Jellyfin 12 用这个
   参数指定 ffmpeg 路径，`encoding.xml` 里的 `EncoderAppPath` 会被它覆盖）
4. `/etc/jellyfin/encoding.xml`：`HardwareAccelerationType=rkmpp`、`EnableHardwareEncoding=true`、
   `HardwareDecodingCodecs=[h264, hevc]`、`EnableDecodingColorDepth10Hevc=false`
5. 重启 jellyfin

## 实测结果（板端）

| 场景 | 结果 |
|---|---|
| `h264_rkmpp` 编码 640x360 / 720p / 1080p | 正常，系统 ffmpeg 解码零警告，PSNR 1080p y34.78/u35.86/v33.93 |
| `hevc_rkmpp` 编码 720p | 正常（hevc Main，60 帧，解码零警告） |
| `mjpeg_rkmpp` 编码 | 正常，标准 baseline JPEG |
| `h264_rkmpp` 解码 | 60/60 帧，与软解**逐比特一致**（Y/U/V PSNR 99） |
| `hevc_rkmpp` 解码 | 60/60 帧，与软解**逐比特一致**（Y/U/V PSNR 99） |
| `-hwaccel rkmpp -hwaccel_output_format drm_prime` | 正常（DRM_PRIME 零拷贝链路） |
| Jellyfin 12.4 端到端 HLS 转码（HEVC 源） | `-hwaccel rkmpp ... -codec:v h264_rkmpp`，FFmpeg 退出码 0，切片 200 且解码零警告 |
| 非 root 用户 / jellyfin 服务用户 | 正常（udev 0666） |
| 1080p 5s 编码 CPU | VPU：user 3.08s；libx264 veryfast：user 18.13s |

## 已知限制

- **10-bit 视频不做硬解**：VPU/libvdecoder 无法解码 10-bit HEVC（实测 0 帧），因此
  `EnableDecodingColorDepth10Hevc=false`，10-bit HEVC 自动走软件解码；H.264 Hi10P 同样不支持
  （Jellyfin 默认认为 rkmpp 支持 Hi10P，遇到此类文件会失败，需软解或转码）。
- 解码走「VPU 解码 → hwdownload → 软件缩放/格式转换 → VPU 编码」，不是全零拷贝；零拷贝的
  `rkrga` 滤镜路径需要真 RGA 硬件，本方案未实现 `librga` 替身。
- CedarX 在解码器初始化时会打印 3 行 `InitializeVideoDecoder ... is 0` 警告（库内部在读取
  `/etc/cedarc.conf` 日志级别之前输出），其余日志已静默。
- 编码器只支持 8-bit 输入，H.265 输出为 VPU 自编码流（本板 ffmpeg 可正常解码）。
- 替换依赖 `libvencoder/libvdecoder` 等全志私有库（板端 `/usr/lib/aarch64-linux-gnu`）。
