#!/bin/sh
# Generate a small local Media Source Extensions test clip. No network.
set -eu
cd "$(dirname "$0")/.."
mkdir -p target/fixtures
# VP9 keyframes change size in both directions on the same stream.
for size in 320x180 640x360; do
    ffmpeg -y -loglevel error -f lavfi -i "testsrc2=size=$size:rate=24:duration=2" \
        -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -threads 2 -g 24 \
        "target/fixtures/$size.webm"
done
printf 'file 320x180.webm\nfile 640x360.webm\nfile 320x180.webm\n' > target/fixtures/sizes.txt
ffmpeg -y -loglevel error -f concat -i target/fixtures/sizes.txt -t 5 -c copy \
    -cluster_time_limit 1000 target/fixtures/video.webm
ffmpeg -y -loglevel error -f lavfi -i sine=frequency=550:duration=5 \
    -ar 48000 -ac 2 -c:a aac -movflags frag_keyframe+empty_moov+default_base_moof \
    -frag_duration 500000 target/fixtures/audio.mp4
ffmpeg -y -loglevel error -f lavfi -i testsrc2=size=320x180:rate=24:duration=5 \
    -c:v libx264 -profile:v high -level:v 3.1 -g 24 -threads 2 \
    -movflags frag_keyframe+empty_moov+default_base_moof target/fixtures/video.mp4
