#!/bin/sh
# Assemble the Store package / GitHub release asset:
#   dist/bananos-pc98-<version>-aarch64.zip   (one folder bananos-pc98/ at its root)
# Run after `ninja -C build-arm kairo98 -j 2`; BIN=<path> overrides the binary.
set -eu
cd "$(dirname "$0")/.."
VER=$(tr -d ' \r\n' < app/VERSION)
BIN=${BIN:-build-arm/kairo98}
[ -f "$BIN" ] || { echo "missing $BIN (build: ninja -C build-arm kairo98 -j 2)" >&2; exit 1; }
OUT=dist/bananos-pc98-$VER-aarch64.zip
STAGE=dist/stage/bananos-pc98
rm -rf dist/stage "$OUT"
mkdir -p "$STAGE/bin" "$STAGE/assets"
cp -f app/launch.sh app/install.sh app/store-remove.sh app/merge-systems.py app/kairo98.conf "$STAGE/"
# Preserve the paths referenced by THIRD_PARTY.md, including nested notices.
cp LICENSE THIRD_PARTY.md "$STAGE/"
for file in third_party/np21w/LICENSES third_party/ymfm/LICENSE \
    third_party/libchdr/LICENSE.txt third_party/libchdr/deps/lzma-*/LICENSE \
    third_party/spleen/LICENSE third_party/drm/include/drm/*.h; do
    mkdir -p "$STAGE/$(dirname "$file")"
    cp -R "$file" "$STAGE/$file"
done
cat > "$STAGE/SOURCE.txt" <<EOF
BananOS-PC98 $VER (GPL-2.0-or-later)
Corresponding source and build scripts:
https://github.com/zjz1012/bananos-pc98/archive/refs/tags/v$VER.zip
See BUILD.md in the source archive and LICENSE and THIRD_PARTY.md here.
EOF
cp -f app/VERSION "$STAGE/VERSION"
cp -f app/assets/icon-256.png app/assets/icon.png "$STAGE/assets/"
cp -f "$BIN" "$STAGE/bin/kairo98"
cp -f assets/kairo98-font.bmp "$STAGE/kairo98-font.bmp"
chmod 755 "$STAGE/launch.sh" "$STAGE/install.sh" "$STAGE/store-remove.sh" "$STAGE/bin/kairo98" "$STAGE/merge-systems.py"
chmod 644 "$STAGE/VERSION" "$STAGE/kairo98.conf" "$STAGE/kairo98-font.bmp" "$STAGE/assets/icon-256.png" "$STAGE/assets/icon.png"
python - "$STAGE" "$OUT" <<'EOF'
import os, sys, zipfile
stage, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as z:
    for d, _, fs in os.walk(stage):
        for f in sorted(fs):
            p = os.path.join(d, f)
            arc = os.path.join("bananos-pc98", os.path.relpath(p, stage)).replace("\\", "/")
            zi = zipfile.ZipInfo(arc, date_time=(2026, 12, 23, 0, 0, 0))
            mode = 0o755 if f.endswith(".sh") or f in ("kairo98", "merge-systems.py") else 0o644
            zi.external_attr = (0o100000 | mode) << 16
            zi.compress_type = zipfile.ZIP_DEFLATED
            with open(p, "rb") as fh:
                z.writestr(zi, fh.read())
print("wrote", out)
EOF
rm -rf dist/stage
python - "$OUT" <<'EOF'
import hashlib, sys
p = sys.argv[1]
h = hashlib.sha256(open(p, "rb").read()).hexdigest()
open(p + ".sha256", "w", encoding="ascii").write(h + "  " + p.rsplit("/", 1)[-1] + "\n")
print(h, p)
EOF
