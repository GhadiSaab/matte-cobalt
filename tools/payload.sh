#!/bin/sh
# Assemble matte-cobalt's sandboxed OCI rootfs into dist/payload-x86_64/
# payload.sh [matte target] [matte checkout]: ../tvos and its Intel target if
# not given.
# Prototype (poc/punch-out): Matte's player plays the video. The UI is drawn
# on the GPU (the `gpu` permission: Matte's Mesa mounted at /run/matte/gpu/lib,
# none in the app); MATTE_COBALT_CPU_UI=1 draws it on the CPU instead, with
# Mesa's llvmpipe carried in the app (from Debian; tried, too slow).
set -eu
cd "$(dirname "$0")/.."

matte=$(cd "${2:-../tvos}" && pwd)
matte_target=${1:-$matte/output/intel/target}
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
    -e MATTE_COBALT_PLAYER="${MATTE_COBALT_PLAYER:-punch-out}" \
    -e MATTE_COBALT_CPU_UI="${MATTE_COBALT_CPU_UI:-}" \
    -v "$PWD:/work" \
    -v "$matte:/tvos:ro" \
    -v "$matte_target:/matte-target:ro" \
    -v "$matte_staging:/matte-staging:ro" \
    matte-cobalt-dev sh -eu <<'EOF'
# Point Cargo's relative path `../tvos` cleanly inside container
ln -sfn /tvos /work/../tvos 2>/dev/null || true
cargo build --locked --release

stage=/work/dist/payload-x86_64
rm -rf "$stage"
mkdir -p "$stage"
chmod 0755 "$stage"

install -D -m 0755 /work/target/release/matte-cobalt "$stage/app/bin/matte-cobalt"

sh tools/stage-core.sh "$stage" /work/evergreen/unpacked

# 2. Collect non-GPU shared library dependencies into /lib, and symlink /lib64 -> lib
# (matching Buildroot's rootfs layout so Buildroot's ld-linux-x86-64.so.2 finds both
# direct and transitive dependencies in its default /lib64 search path).
mkdir -p "$stage/lib"
ln -s lib "$stage/lib64"
mesa=""
gpu_libs='libEGL* libGLES* libGL* libgbm* libdrm* libgallium* libLLVM*'
if [ "$MATTE_COBALT_CPU_UI" = 1 ]; then
    # Mesa's software renderer: glvnd's EGL/GLES, Mesa's EGL vendor, llvmpipe.
    gl=/usr/lib/x86_64-linux-gnu
    mesa="$gl/libEGL_mesa.so.0 $(ls $gl/libgallium-*.so) $gl/libGLdispatch.so.0"
    mkdir -p "$stage/lib/dri" "$stage/usr/share/glvnd/egl_vendor.d"
    for f in $mesa; do cp -L "$f" "$stage/lib/$(basename "$f")"; done
    for d in swrast_dri.so kms_swrast_dri.so libdril_dri.so; do
        if [ -e "$gl/dri/$d" ]; then cp -L "$gl/dri/$d" "$stage/lib/dri/$d"; fi
    done
    cp /usr/share/glvnd/egl_vendor.d/50_mesa.json "$stage/usr/share/glvnd/egl_vendor.d/"
    mesa="$mesa $stage/lib/dri/*.so"
    gpu_libs=''
fi
{ ldd /work/target/release/matte-cobalt; for f in $mesa; do ldd "$f"; done; } 2>/dev/null | awk '
    /=> \// { print $3 }
' | sort -u | while read -r lib; do
    base=$(basename "$lib")
    # With the `gpu` permission, Matte's Mesa comes from /run/matte/gpu/lib.
    skip=""
    set -f
    for pat in $gpu_libs; do
        case "$base" in $pat) skip=1 ;; esac
    done
    set +f
    [ -z "$skip" ] || continue
    case "$base" in
        libc.so*|libm.so*|libdl.so*|libpthread.so*|librt.so*|libresolv.so*|libstdc++.so*|libgcc_s.so*|ld-linux*)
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
