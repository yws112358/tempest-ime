"""Package the built mod files into an unsigned .tempest (zip) archive."""
import os
import sys
import zipfile

ver = sys.argv[1].lstrip("v") if len(sys.argv) > 1 else "0.0.0"
root = "package"

manifest = f"""[mod]
id = "paladins-ime"
name = "Paladins IME (Chinese Input Fix)"
version = "{ver}"

[[mod.authors]]
name = "yws112358"

[build]
format = 3
tool = "tempest-launcher"
"""
with open(os.path.join(root, "manifest.toml"), "w", encoding="utf-8", newline="\n") as f:
    f.write(manifest)

entries = [
    ("dlls/64/PaladinsIME.dll", "package/dlls/64/PaladinsIME.dll"),
    ("files/ChaosGame/Config/ime.ini", "package/files/ChaosGame/Config/ime.ini"),
    ("scripts/main.lua", "package/scripts/main.lua"),
    ("manifest.toml", "package/manifest.toml"),
]
out = f"paladins-ime-{ver}.tempest"
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for arc, src in entries:
        z.write(src, arc)
print("Packed", out)
