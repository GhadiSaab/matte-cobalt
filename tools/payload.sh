#!/bin/sh
# Assemble matte-cobalt's sandboxed OCI rootfs into dist/payload-x86_64/
# using Option B (Matte host GPU runtime mounted at /run/matte/gpu/lib —
# ZERO Mesa/LLVM/DRI drivers inside the OCI app!).
set -eu
cd "$(dirname "$0")/.."

matte_target=${1:-../tvos/output/qemu/target}
matte_target=$(cd "$matte_target" && pwd)
matte_staging=$(cd "$(dirname "$matte_target")/staging" && pwd)

mkdir -p dist
cargo_cache=/work/.cargo-cache
mount_cache=""
if [ -d ../matte-web/.cargo-cache ]; then
    mount_cache="-v $(cd ../matte-web/.cargo-cache && pwd):/cargo-cache"
    cargo_cache=/cargo-cache
fi

docker run --rm -i $mount_cache -e CARGO_HOME="$cargo_cache" \
    -v "$PWD:/work" \
    -v "$(cd ../tvos && pwd):/tvos:ro" \
    -v "$matte_target:/matte-target:ro" \
    -v "$matte_staging:/matte-staging:ro" \
    matte-cobalt-dev sh -eu <<'EOF'
# Point Cargo's relative path `../tvos` cleanly inside container
ln -sfn /tvos /work/../tvos 2>/dev/null || true
# Expose only Matte's libavcodec/libavutil (avoiding Buildroot's libc/libm linker scripts)
mkdir -p /tmp/matte-ff-lib
ln -sf /matte-target/usr/lib/libavcodec.so.63 /tmp/matte-ff-lib/libavcodec.so
ln -sf /matte-target/usr/lib/libavutil.so.61 /tmp/matte-ff-lib/libavutil.so
MATTE_FFMPEG_INC=/matte-staging/usr/include MATTE_FFMPEG_LIB=/tmp/matte-ff-lib cargo build --release

stage=/work/dist/payload-x86_64
rm -rf "$stage"
mkdir -p "$stage"
chmod 0755 "$stage"

install -D -m 0755 /work/target/release/matte-cobalt "$stage/app/bin/matte-cobalt"

# 1. Google Cobalt 25 Evergreen core (38 MB raw / 15.3 MB compressed, 0 external deps!)
mkdir -p "$stage/app/cobalt/lib" "$stage/app/cobalt/content/fonts" "$stage/app/cobalt/fonts/config"
cp -L /work/evergreen/unpacked/lib/libcobalt.so "$stage/app/cobalt/lib/libcobalt.so"
cp -a /work/evergreen/unpacked/content/. "$stage/app/cobalt/content/"
# Cobalt Evergreen loads version="1" fonts.xml + .woff2 files from <content_dir>/fonts/.
cp -a /work/starboard-ref/starboard/content/fonts/font_files/. "$stage/app/cobalt/content/fonts/"
# Strip <package> wrapper elements from Cobalt's master fonts.xml (Cobalt's runtime XML
# parser expects unwrapped <family>/<alias> elements and rejects raw <package> tags).
python3 - /work/starboard-ref/starboard/content/fonts/config/common/fonts.xml "$stage/app/cobalt/content/fonts/fonts.xml" <<'PYEOF'
import sys, xml.etree.ElementTree as ET
tree = ET.parse(sys.argv[1])
root = tree.getroot()
new_children = []
for child in list(root):
    if child.tag == "package":
        if child.attrib.get("name", "").startswith("!"):
            continue
        new_children.extend(list(child))
    else:
        new_children.append(child)
root[:] = new_children
tree.write(sys.argv[2], encoding="utf-8", xml_declaration=True)
PYEOF
cp "$stage/app/cobalt/content/fonts/fonts.xml" "$stage/app/cobalt/fonts/config/fonts.xml"
ln -s ../content/fonts "$stage/app/cobalt/fonts/font_files"

# 2. Collect non-GPU shared library dependencies into /lib, and symlink /lib64 -> lib
# (matching Buildroot's rootfs layout so Buildroot's ld-linux-x86-64.so.2 finds both
# direct and transitive dependencies in its default /lib64 search path).
mkdir -p "$stage/lib"
ln -s lib "$stage/lib64"
ldd /work/target/release/matte-cobalt 2>/dev/null | awk '
    /=> \// { print $3 }
' | sort -u | while read -r lib; do
    base=$(basename "$lib")
    case "$base" in
        libEGL*|libGLES*|libGL*|libgbm*|libdrm*|libgallium*|libLLVM*|libavcodec*|libavutil*|libswscale*|libswresample*|libc.so*|libm.so*|libdl.so*|libpthread.so*|librt.so*|libresolv.so*|libstdc++.so*|libgcc_s.so*)
            continue ;;
    esac
    [ -e "$lib" ] || continue
    cp -L "$lib" "$stage/lib/$base"
done

# 3. Use Matte's own glibc (2.44) + libstdc++ in /lib so host /run/matte/gpu/lib Mesa
# loads with 100% matching glibc ABI!
cp -L /matte-target/lib64/ld-linux-x86-64.so.2 "$stage/lib/ld-linux-x86-64.so.2"
for lib in libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1 libresolv.so.2 libnss_dns.so.2 libnss_files.so.2 libgcc_s.so.1 libstdc++.so.6; do
    if [ -e "/matte-target/lib/$lib" ]; then
        cp -L "/matte-target/lib/$lib" "$stage/lib/$lib"
    elif [ -e "/matte-target/usr/lib/$lib" ]; then
        cp -L "/matte-target/usr/lib/$lib" "$stage/lib/$lib"
    fi
done

rm -f "$stage/etc/resolv.conf"
rm -rf "$stage/data" "$stage/cache" "$stage/tmp" "$stage/proc" "$stage/dev" "$stage/run" "$stage/sys"
chmod -R a+rX "$stage"
du -sh "$stage"
EOF

cp manifest.json dist/manifest-x86_64.json
