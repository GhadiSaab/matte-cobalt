"""Combine independently signed Matte app manifests under one registry tag."""
from hashlib import sha256
import json
from pathlib import Path
import shutil
import sys

version = sys.argv[1]
root = Path("dist/multi")
out = root / "oci"
tag = "org.opencontainers.image.ref.name"
index_type = "application/vnd.oci.image.index.v1+json"
children = []
signatures = []
if out.exists():
    shutil.rmtree(out)
for arch, platform in [("x86_64", "amd64"), ("aarch64", "arm64")]:
    src = root / f"oci-{arch}"
    shutil.copytree(src / "blobs", out / "blobs", dirs_exist_ok=True)
    descriptors = json.loads((src / "index.json").read_bytes())["manifests"]
    by_tag = {d["annotations"][tag]: d for d in descriptors}
    child = by_tag[version]
    signatures.append(by_tag[child["digest"].replace(":", "-") + ".sig"])
    child.pop("annotations")
    child["platform"] = {"os": "linux", "architecture": platform}
    children.append(child)

def index(manifests):
    return json.dumps({"schemaVersion": 2, "mediaType": index_type,
                       "manifests": manifests}, separators=(",", ":")).encode()

payload = index(children)
digest = sha256(payload).hexdigest()
(out / "blobs/sha256" / digest).write_bytes(payload)
release = {"mediaType": index_type, "size": len(payload), "digest": "sha256:" + digest,
           "annotations": {tag: version}}
(out / "index.json").write_bytes(index([release, *signatures]))
shutil.copyfile(src / "oci-layout", out / "oci-layout")
