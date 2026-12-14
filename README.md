# matte-cobalt

Matte host for Cobalt 25 Evergreen and Starboard 16 on x86-64 and ARM64. The default
build renders the UI with EGL on GBM and exports DMA-BUFs to Matte. The GPU
driver comes from the system through the manifest's `gpu` permission.

## Automatic hardware selection

The registry serves one Cobalt version. Matte selects the signed Linux
image for the CPU architecture. All ARM64 boards use the same binary.
At launch, Matte supplies `MATTE_BOARD` to GPU apps. Only `rpi3` enables
the lighter profile. Unknown boards and older shells retain the normal
settings. Deploy the updated appd with Cobalt for Pi 3 support.

The Pi 3 UI submits at most 30 frames per second. It reports a 384 MiB
CPU budget to Evergreen and allows 16 MiB for compressed video. These are
engine budgets. The manifest's cgroup limit is shared across ARM boards.
The separate video path advertises AVC Baseline, Main and High through
level 4.1 at up to 1080p30 to suit Matte's V4L2 M2M decoder. A source
without compatible clear AVC and AAC may be unavailable.

## Rendering

Set these variables in the app manifest before packaging.

| Variable | Default | Effect |
| --- | --- | --- |
| `COBALT_UI` | `auto` | Fit the UI inside 1280×720 on Pi 3 and 1920×1080 elsewhere. Use `720p` for 1280×720 or `native` for the stage size up to 3840×2160. |
| `COBALT_STATS` | off | Set to `1` for commit intervals, superseded frames and time from an input event to the next newly rendered UI commit. |

The initial stage sets the UI aspect ratio. Smaller displays keep their own
size. Starboard's video pixel ratio reports the separate output scale, e.g.
2 for a 1080p UI on a UHD stage. Actual video quality also depends on the
decoder, the application and the network. A commit is the shell accepting a
frame. It does not measure when the TV showed that frame. Idle periods can
produce long intervals.

The host waits for Matte events and Starboard deadlines. It signals Ready
after the first accepted frame. A committed GBM slot stays locked until Matte
releases it, including across suspension. Data records live in `/data/cobalt`
and the engine cache in `/cache/cobalt`.

## Playback

Cobalt handles the application, downloads and demuxing. The punch-out player
feeds clear H.264 (Pi 3) or VP9/AV1 (other boards) video and AAC audio to Matte via IVF and ADTS pipes.
Matte selects its available decoding path and displays the picture underneath
the transparent UI. Use the matching Matte checkout with OpenStream,
StreamBounds and progress events for positioned video and frame-drop counts.
Older OpenStream shells can only show full-screen video. The player supports
one stream, pause and normal speed. Seeking replaces the stream. Protected
playback is unsupported.

The release host accepts launch links for https://www.youtube.com/tv.
Debug builds also accept a loopback test page. The host does not alter
Evergreen or filter the page. A working port does not establish approval
to distribute YouTube. Review [YouTube's terms](https://www.youtube.com/static?template=terms)
and [device partner requirements](https://developers.google.com/youtube/devices)
before distribution.

## Build and test

Use the sibling `../tvos` checkout, its built Intel target and staging
libraries, the local `evergreen/unpacked` and `starboard-ref` trees, and the
`matte-cobalt-dev` image built from Dockerfile.dev. The OCI script builds
the payload and signs the local layout. It does not publish it.

```sh
./tools/oci.sh
```

For a release covering both architectures, run the following command
with matching Matte target roots. It uses the same signing key as the
local build, verifies the pinned ARM64 Evergreen archive and produces
`dist/multi/cobalt-oci.tar` for the release workflow. The single-architecture
script above remains useful for local development.

```sh
sh tools/multi.sh ../tvos/output/intel/target ../tvos/output/rpi3/target
```

The OCI artifact carries `assets/banner.png`, Cobalt's tile on Matte's Home
and in the Store: a play button on Cobalt's red, drawn like Matte's own
apps. `tools/art.py` regenerates it and `assets/icon.png` from the colour in
`manifest.json`; it needs `rsvg-convert` or `resvg`.

For diagnostics, `MATTE_COBALT_CPU_UI=1` at build time bundles software
Mesa and uses a CPU surface. `MATTE_COBALT_PLAYER=texture` selects the older
FFmpeg texture prototype. Keep both unset for normal builds.

In the development container with this checkout at /work, the SDK checkout
at /tvos, the staged payload's app directory at /app, writable /data and
/cache, and /dev/dri/renderD128 available, run the following offline.

```sh
cargo test --locked
make test
cargo build --locked
for profile in 720p 1080p native; do
    COBALT_UI=$profile python3 tools/smoke.py target/debug/matte-cobalt
done
```

The smoke test uses a local animation and simulated Matte sockets. It checks
GPU buffer export, rejection recovery, suspension and resumption. Use a
real Matte device for playback, ad transitions, A/V sync, thermal behavior,
display latency and long-session measurements.

For the media test, run `tools/fixtures.sh` on a host with FFmpeg, then
`python3 tools/smoke.py target/debug/matte-cobalt --media` in the same
container setup. Evergreen demuxes the generated VP9 and AAC tracks.
To exercise Pi 3 selection with the same executable, run
`MATTE_BOARD=rpi3 MESA_GLES_VERSION_OVERRIDE=2.0 python3 tools/smoke.py target/debug/matte-cobalt --media`.
This uses a fragmented MP4 with H.264. Verify that FFmpeg decodes the
captured IVF with `ffmpeg -v error -xerror -i target/fixtures/out.ivf -f null -`.
On hardware, check V4L2 M2M selection, input latency, memory pressure
and A/V sync over sustained playback on both 512 MiB and 1 GiB boards.
The mock shell checks the video rectangle, reads both pipes and saves
the generated test outputs under `target/fixtures`. Check them on an
Intel host with a VA-API driver using the following commands.

```sh
ffmpeg -v error -xerror -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 \
  -hwaccel_output_format vaapi -i target/fixtures/out.ivf \
  -vf 'hwdownload,format=nv12' -f null -
ffmpeg -v error -xerror -i target/fixtures/out.aac -f null -
```

For a software UI comparison, build the debug host with
`MATTE_COBALT_CPU_UI=1 cargo build --locked` and run
`LIBGL_ALWAYS_SOFTWARE=1 python3 tools/smoke.py target/debug/matte-cobalt --software`.
Rebuild without the flag to restore GPU rendering.
