# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (c) 2026 Jeno081209

#!/usr/bin/env python3
"""把 dist/ 里的 manifest + .so + icon 打成 .levipack（zip）。"""
import json
import os
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DIST = os.path.join(ROOT, "dist")

with open(os.path.join(DIST, "manifest.json"), encoding="utf-8") as f:
    manifest = json.load(f)

name = manifest["name"]
version = manifest["version"]
entry = manifest["entry"]
pkg = os.path.join(DIST, f"{name}_{version}.levipack")

with zipfile.ZipFile(pkg, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(os.path.join(DIST, "manifest.json"), "manifest.json")
    z.write(os.path.join(DIST, entry), entry)
    icon = os.path.join(DIST, "icon.png")
    if os.path.exists(icon):
        z.write(icon, "icon.png")

print(f"==> 包 {pkg} {os.path.getsize(pkg)} B")
