# matte-cobalt

Minimal, zero-Slint **Google Cobalt 25 Evergreen (Starboard 16)** host for **Matte OS**, delivering hardware-accelerated YouTube TV over zero-copy GBM/EGL DMA-BUF.

## Highlights
- **OCI package size:** ~49 MB (zero Mesa/LLVM or Debian multimedia `.so`s bundled; uses Matte's `/run/matte/gpu/lib` via `"gpu"` permission).
- **Performance (Matte QEMU `--gpu virgl`, 1080p):** ~1.8% of 1 CPU core idle, ~113 MiB PSS RAM, 10–14 ms GPU frame times (60 fps).
- **Video playback:** Matte's FFmpeg (`libavcodec` + `libavutil`) with direct 3-plane YUV420 (`kSbDecodeTargetFormat3PlaneYUVI420`, zero `libswscale`).
- **Resolution:** Supports up to 4K (`3840×2160`) native display output.
- **Compliance:** Uses unmodified Apache-2.0 Google Cobalt Evergreen binaries loading `https://www.youtube.com/tv` (no private APIs or stream hijacking).

## Build
Requires a built Matte OS checkout at `../tvos` (for `matte-sdk` and Buildroot staging/target libs) and the `matte-cobalt-dev` Docker image (`docker build -f Dockerfile.dev -t matte-cobalt-dev .`).

```sh
./tools/payload.sh
./tools/oci.sh
```
