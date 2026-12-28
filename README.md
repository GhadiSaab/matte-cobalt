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

On GPU builds the UI follows display refresh during navigation. After
1.5 seconds without input, continuous animation is limited to about 30
frames per second. A key, link or focus event restores interactive
pacing immediately. Pi 3 keeps its existing 30 fps limit. Video runs
independently. Add `--pace` to the GPU smoke test to measure both phases.

The initial stage sets the UI aspect ratio. Smaller displays keep their own
size. Starboard's video pixel ratio reports the separate output scale, e.g.
2 for a 1080p UI on a UHD stage. When Matte changes display mode, the
host updates that ratio while keeping the existing graphics allocation.
Actual video quality also depends on the
decoder, the application and the network. A commit is the shell accepting a
frame. It does not measure when the TV showed that frame. Idle periods can
produce long intervals.

The host waits for Matte events and Starboard deadlines. It signals Ready
after the first accepted frame. A committed GBM slot stays locked until Matte
releases it, including across suspension. Data records live in `/data/cobalt`
and the engine cache in `/cache/cobalt`.

### If Cobalt asks for GPU acceleration

The standard build needs a GPU that Matte can use. In QEMU, start the VM
with `just run-qemu --gpu virgl` from the Matte checkout. If Matte cannot
provide GPU access, Cobalt returns to Home and saves the warning in
Notifications. The development build's CPU renderer is separate.

### If Cobalt can't connect

Without a network at launch, Cobalt shows a warning and tries again by itself
once Matte has an address. OK tries at once and Back returns to Home. Back
also returns to Home from a page that is still loading, for instance when the
server never answers.

## Playback

Cobalt handles the application, downloads and demuxing. The punch-out player
feeds clear video and AAC audio to Matte via IVF and ADTS pipes. Pi 3 uses
H.264 up to 1080p30. Elsewhere the host queries Matte's `Decoders` API: boards
with hardware VP9 or AV1 advertise up to 4K60 (and HDR where hardware supports
it), while boards that decode VP9 in software (such as Raspberry Pi 5) cap at
1440p60 8-bit SDR VP9 and omit software AV1 so YouTube selects VP9 instead of
slower CPU-decoded AV1 or unsustainable 4K streams. Clear MP4 H.264 stays
capped at level 4.2 (1080p60). Older shells without `Decoders` fall back to
advertising VP9, AV1 and H.264 up to 4K60.
On boards other than Pi 3, Evergreen can buffer up to 30 MiB of compressed
video through 1080p. Above 1080p the budget rises to 100 MiB for 8-bit
video and 160 MiB for higher bit depths. The pool grows on demand.
Matte selects its available decoding path and displays the picture underneath
the transparent UI. Use the matching Matte checkout with OpenStream,
StreamBounds and progress events for positioned video and frame-drop counts.
Older OpenStream shells can only show full-screen video. The player supports
one stream, pause and normal speed: at any other speed the video plays on at
1x, and a notification says so. Seeking replaces the stream. Protected
playback is unsupported.

The release host accepts launch links for https://www.youtube.com/tv.
Matte can send a new TV link to the running app. While covered or suspended,
the host keeps the latest link until focus returns. Back sends Escape and OK
sends Enter. The host gives Evergreen a turn between queued remote actions.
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

A release is a tag. Bump the version in `manifest.json` through a pull
request, then push the tag `vX.Y.Z` on that commit of `main`: `release.yml`
runs `tools/multi.sh` against the Bootlin glibc sysroots Matte's images use,
signs with the `MATTE_APP_KEY` secret and publishes the index to ghcr as
`latest`. Merging a feature or a fix publishes nothing by itself.

The OCI artifact carries `assets/icon.png` (shown in Settings and beside
notifications) and `assets/banner.png`, Cobalt's tile on Matte's Home and
in the Store: a play button on Cobalt's red, drawn like Matte's own apps.
`tools/art.py` regenerates both from the colour in `manifest.json`; it
needs `rsvg-convert` or `resvg`.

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
python3 tools/smoke.py target/debug/matte-cobalt --no-gpu
python3 tools/smoke.py target/debug/matte-cobalt --no-gpu --term
for profile in 720p 1080p native; do
    COBALT_UI=$profile python3 tools/smoke.py target/debug/matte-cobalt
done
python3 tools/smoke.py target/debug/matte-cobalt --offline
python3 tools/smoke.py target/debug/matte-cobalt --dead=hang
python3 tools/smoke.py target/debug/matte-cobalt --dead=close
```

With `--term` it stops Cobalt with SIGTERM, as appd does, in place of Matte's
stop event. The smoke test uses a local animation and simulated Matte sockets. It checks
GPU buffer export, rejection recovery, display mode changes and re-entering
a focusable local Search control with OK after Back and suspend/resume. Use a
real Matte device for playback, ad transitions, A/V sync, thermal behavior,
display latency and long-session measurements.

The punch-out player reports size changes at their media timestamps and
keeps frame counters across seeks. For VP9 profile 0 it reads keyframe
sizes even if the WebM track still advertises the original dimensions. The VP9 test changes from 320×180 to
640×360 and back within one stream. To check the captured frames after
the media test, expect runs of 48, 48 and 24 frames in that order.

```sh
ffprobe -v error -show_entries frame=width,height -of csv=p=0 target/fixtures/out.ivf | uniq -c
```

For the media test, run `tools/fixtures.sh` on a host with FFmpeg, then
`python3 tools/smoke.py target/debug/matte-cobalt --media` in the same
container setup. Evergreen demuxes the generated VP9 and AAC tracks.
Add `--cover` to open another app over the playing video instead of
suspending: Matte ends the stream, and Cobalt must resume where it was.
`--cover=paused` does the same with a paused video, which must stay paused,
and `--cover=left-paused` with a page that doesn't play it on return.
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
