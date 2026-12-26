#!/bin/sh
# Stage both GPU hosts against the corresponding Matte target libraries.
set -eu
cd "$(dirname "$0")/.."
x86=$(cd "${1:?x86_64 Matte target directory}" && pwd)
arm=$(cd "${2:?aarch64 Matte target directory}" && pwd)
mkdir -p evergreen dist/keys
crx=evergreen/arm64.crx
if [ ! -f "$crx" ]; then
    curl -fLSs --retry 3 https://github.com/youtube/cobalt/releases/download/25.lts.60/cobalt_evergreen_5.60.2_arm64_sbversion-16_release.crx -o "$crx.tmp"
    mv "$crx.tmp" "$crx"
fi
echo "b99b71232af3a4f9af64cb22ace558739604f98c87ea783613f469409e3758e3  $crx" | sha256sum -c -
# The x86-64 Evergreen core and Cobalt's Starboard sources, fetched when
# missing (as on a CI runner) from the same pinned 25.lts.60 release.
if [ ! -d evergreen/unpacked ]; then
    crx=evergreen/cobalt.crx
    if [ ! -f "$crx" ]; then
        curl -fLSs --retry 3 https://github.com/youtube/cobalt/releases/download/25.lts.60/cobalt_evergreen_5.60.2_x64_sbversion-16_release.crx -o "$crx.tmp"
        mv "$crx.tmp" "$crx"
    fi
    echo "0230e95477b2203cb09bdd6efc8f7a1834d5e81f6479795a68e2f5156d8699b7  $crx" | sha256sum -c -
    python3 -m zipfile -e "$crx" evergreen/unpacked.tmp
    mv evergreen/unpacked.tmp evergreen/unpacked
fi
if [ ! -d starboard-ref/starboard ]; then
    rm -rf starboard-ref
    git clone -q --depth 1 --branch 25.lts.60 --filter=blob:none --sparse \
        https://github.com/youtube/cobalt.git starboard-ref
    git -C starboard-ref sparse-checkout set starboard
fi
docker build -t matte-cobalt-arm64 - < Dockerfile.arm64
cache=$PWD/.cargo-cache
if [ -d ../matte-web/.cargo-cache ]; then cache=$(cd ../matte-web/.cargo-cache && pwd); fi
docker run --rm -i -v "$PWD:/work" -v "$(cd ../tvos && pwd):/tvos:ro" \
    -v "$cache:/cargo-cache" -e CARGO_HOME=/cargo-cache -e CARGO_TARGET_DIR=/work/target/multi \
    -v "$x86:/x86_64:ro" -v "$arm:/aarch64:ro" matte-cobalt-arm64 sh -eu <<'BUILD'
cargo build --release --locked
cargo build --release --locked --target aarch64-unknown-linux-gnu
rm -rf target/multi/arm-core
python3 -m zipfile -e evergreen/arm64.crx target/multi/arm-core
for arch in x86_64 aarch64; do
    stage=dist/multi/$arch
    rm -rf "$stage"
    mkdir -p "$stage/lib"
    case "$arch" in
        x86_64) loader=ld-linux-x86-64.so.2; core=evergreen/unpacked; bin=target/multi/release ;;
        aarch64) loader=ld-linux-aarch64.so.1; core=target/multi/arm-core; bin=target/multi/aarch64-unknown-linux-gnu/release ;;
    esac
    # Matte's glibc (Buildroot) searches only /lib64 and /usr/lib64 on both
    # architectures, as on the box's rootfs where /lib64 links to /lib.
    ln -s lib "$stage/lib64"
    install -D -m 0755 "$bin/matte-cobalt" "$stage/app/bin/matte-cobalt"
    sh tools/stage-core.sh "$stage" "$core"
    for lib in "$loader" libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2 libnss_dns.so.2 libnss_files.so.2 libgcc_s.so.1 libstdc++.so.6; do
        for dir in lib lib64 usr/lib; do
            if [ -f "/$arch/$dir/$lib" ]; then
                cp -L "/$arch/$dir/$lib" "$stage/lib/"
                break
            fi
        done
    done
    for lib in "$loader" libc.so.6 libm.so.6 libgcc_s.so.1 libstdc++.so.6; do
        test -s "$stage/lib/$lib" || { echo "Missing $arch $lib" >&2; exit 1; }
    done
    python3 - "$arch" "$stage" <<'PYTHON'
from pathlib import Path
import sys
arch, stage = sys.argv[1:]
for path in [*Path(stage, "lib").iterdir(), Path(stage, "app/bin/matte-cobalt"),
             Path(stage, "app/cobalt/lib/libcobalt.so")]:
    with path.open("rb") as stream:
        header = stream.read(20)
    if header[:6] != b"\x7fELF\x02\x01" or int.from_bytes(header[18:20], "little") != {"x86_64": 62, "aarch64": 183}[arch]:
        sys.exit(f"Wrong ELF architecture for {arch} in {path}")
PYTHON
    chmod -R a+rX "$stage"
done
BUILD
appctl() {
    cargo run -q --manifest-path ../tvos/src/Cargo.toml -p matte-appctl -- "$@"
}
if [ ! -f dist/keys/key.pem ]; then appctl keygen dist/keys; fi
ver=$(python3 -c 'import json; print(json.load(open("manifest.json"))["version"])')
for arch in x86_64 aarch64; do
    python3 - "$arch" > "dist/multi/$arch.json" <<'PYTHON'
import json, sys
manifest = json.load(open("manifest.json"))
manifest["arch"] = sys.argv[1]
print(json.dumps(manifest, indent=2))
PYTHON
    rm -rf "dist/multi/oci-$arch"
    appctl pack "dist/multi/$arch.json" "dist/multi/$arch" "dist/multi/oci-$arch" \
        --tag "$ver" --key dist/keys/key.pem --reference ghcr.io/ghadisaab/matte-cobalt \
        --tag-signature --icon assets/icon.png --banner assets/banner.png
done
python3 tools/multi.py "$ver"
tar -C dist/multi -cf dist/multi/cobalt-oci.tar oci
