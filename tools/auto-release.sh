#!/bin/sh
# Run by .github/workflows/auto-release.yml on each push to main. When a
# commit since the last release is a feature or a fix (anything but chore,
# ci, docs, style, test, refactor or build), bump manifest.json's patch
# version, commit "chore: release X", tag vX and print X. Print nothing
# when there is nothing to release, or when manifest.json already names a
# version not tagged yet: someone is releasing that one by hand.
set -eu
cd "$(dirname "$0")/.."
ver=$(python3 -c 'import json; print(json.load(open("manifest.json"))["version"])')
if ! git rev-parse -q --verify "refs/tags/v$ver" >/dev/null; then
    echo "v$ver is not tagged yet: left to a release by hand" >&2
    exit 0
fi
changes=$(git log --no-merges --format=%s "v$ver..HEAD" |
    grep -Ev '^(chore|ci|docs|style|test|refactor|build)(\([^)]*\))?!?:' || true)
if [ -z "$changes" ]; then
    echo "No feature or fix since v$ver" >&2
    exit 0
fi
next=$(echo "$ver" | awk -F. '{ printf "%d.%d.%d", $1, $2, $3 + 1 }')
sed -i "s/^\(  \"version\": \"\)$ver\"/\1$next\"/" manifest.json
test "$(python3 -c 'import json; print(json.load(open("manifest.json"))["version"])')" = "$next"
git commit -q -m "chore: release $next" manifest.json
git -c tag.gpgSign=false tag -a -m "Cobalt $next" "v$next"
echo "$next"
