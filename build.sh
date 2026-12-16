#!/usr/bin/env bash
set -euo pipefail

IMAGE="${DEVKIT_IMAGE:-devkitpro/devkita64:latest}"
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

if [[ "${1:-}" == "clean" ]]; then
    docker run --rm -v "${SCRIPT_DIR}:/src" -w /src "${IMAGE}" make clean
    exit 0
fi

# Optional: pass path to APK to extract its launcher icon as Switch 256x256 baseline icon.jpg
if [[ -n "${1:-}" && -f "${1}" ]]; then
    echo "Extracting 256x256 Switch icon from ${1}..."
    python3 - "${1}" "${SCRIPT_DIR}/icon.jpg" <<'PY'
import io, sys, zipfile
from PIL import Image
apk_path, out_path = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(apk_path) as z:
    raw = z.read("res/mipmap-nodpi-v4/ic_launcher.png")
im = Image.open(io.BytesIO(raw)).convert("RGBA")
bg = Image.new("RGBA", im.size, (0, 0, 0, 255))
flat = Image.alpha_composite(bg, im).convert("RGB").resize((256, 256), Image.LANCZOS)
flat.save(out_path, format="JPEG", quality=92, progressive=False, optimize=False)
PY
fi

docker run --rm -v "${SCRIPT_DIR}:/src" -w /src "${IMAGE}" make -j"$(nproc)"
echo "Built: ${SCRIPT_DIR}/megamangg_nx.nro"
