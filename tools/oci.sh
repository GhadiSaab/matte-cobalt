#!/bin/sh
# oci.sh [matte checkout] [output]: ../tvos and dist/oci if not given.
set -eu
cd "$(dirname "$0")/.."

matte=${1:-../tvos}
out=${2:-dist/oci}
matte=$(cd "$matte" && pwd)

sh tools/payload.sh "$matte/output/intel/target" "$matte"

mkdir -p dist/keys
if [ ! -f dist/keys/key.pem ]; then
    cargo run -q --manifest-path "$matte/src/Cargo.toml" -p matte-appctl -- \
        keygen dist/keys
fi

ver=$(python3 -c 'import json; print(json.load(open("manifest.json"))["version"])')
rm -rf "$out"
cargo run -q --manifest-path "$matte/src/Cargo.toml" -p matte-appctl -- \
    pack manifest.json dist/payload-x86_64 "$out" \
    --tag "$ver" --key dist/keys/key.pem --reference ghcr.io/ghadisaab/matte-cobalt --tag-signature \
    --icon assets/icon.png --banner assets/banner.png

pub=$(cat dist/keys/key.pub)
cat > dist/repo.toml <<REPO
format = 2
name = "Local Cobalt Dev"
description = "Local matte-cobalt PoC repository"

[[apps]]
id = "dev.ghadisaab.cobalt"
oci = "ghcr.io/ghadisaab/matte-cobalt"
name = "Cobalt"
summary = "Google Cobalt 25 Evergreen PoC"
description = "Cobalt 25 Evergreen with GPU rendering and Matte player integration."
color = "#DC2626"
mono = "Co"
categories = ["video"]
keys = [{ id = "dev", pem = """
$pub
""" }]
REPO

echo "Packed OCI layout at: $out"
du -sh "$out"
