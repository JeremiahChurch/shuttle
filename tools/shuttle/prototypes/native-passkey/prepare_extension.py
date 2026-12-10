#!/usr/bin/env python3
"""Copy a pinned stock extension without changing any extension byte."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil

p = argparse.ArgumentParser()
p.add_argument("source", type=Path)
p.add_argument("destination", type=Path)
a = p.parse_args()
manifest = json.loads((a.source / "manifest.json").read_text())
if manifest["version"] != "8.12.46.29":
    p.error("unsupported extension version")
digest = hashlib.sha256((a.source / "background/background.js").read_bytes()).hexdigest()
if digest != "4317acb43cc55051cd419d6dd4ede0a2c1dd9eae94a8cb28a4ee0431f7f2a6cd":
    p.error("unsupported stock background hash")
if a.destination.exists():
    p.error("destination exists; choose a separate copy")
if any(f.is_symlink() for f in a.source.rglob("*")):
    p.error("extension source must not contain symbolic links")
shutil.copytree(a.source, a.destination)
for src in a.source.rglob("*"):
    if src.is_file():
        dst = a.destination / src.relative_to(a.source)
        if hashlib.sha256(src.read_bytes()).digest() != hashlib.sha256(dst.read_bytes()).digest():
            p.error("stock copy verification failed")
print(json.dumps({"version": manifest["version"], "background_sha256": digest, "byte_identical": True}))
