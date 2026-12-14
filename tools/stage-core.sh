#!/bin/sh
set -eu
stage=$1
core=$2
# 1. Google Cobalt 25 Evergreen core (38 MB raw / 15.3 MB compressed, 0 external deps!)
mkdir -p "$stage/app/cobalt/lib" "$stage/app/cobalt/content/fonts" "$stage/app/cobalt/fonts/config"
cp -L "$core"/lib/libcobalt.so "$stage/app/cobalt/lib/libcobalt.so"
cp -a "$core"/content/. "$stage/app/cobalt/content/"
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
