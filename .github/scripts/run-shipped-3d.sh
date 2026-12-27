#!/usr/bin/env bash
# Unpacks Camp walk's package (a 3D game) in a new folder and runs it from
# there on the GPU (a Vulkan driver and a display must be there: CI gives
# lavapipe and Xvfb), with Vulkan's validation layer. The run must pass, the
# layer must have been loaded and have found nothing, and its last frame must
# show a scene, not one colour.
# Usage: run-shipped-3d.sh <packages folder> <folder to run in>
set -euo pipefail
packages=$1
work=$2
mkdir -p "$work"
cd "$work"
for archive in "$packages"/camp_walk-*.zip "$packages"/camp_walk-*.tar.gz; do
  if [ -e "$archive" ]; then
    cmake -E tar xf "$archive"
  fi
done
game=$(ls -d camp_walk-*/)

status=0
KIN_RENDER_BACKEND=gpu SDL_AUDIO_DRIVER=dummy \
  VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_DEBUG=layer \
  VK_VALIDATION_REPORT_FLAGS=error:warn VK_VALIDATION_DEBUG_ACTION=VK_DBG_LAYER_ACTION_LOG_MSG \
  "./${game}camp_walk" --headless --frames=120 --seed=7 --report=report.json --screenshot=camp.png \
  > run.log 2>&1 || status=$?
if [ "$status" -ne 0 ] || ! grep -q '"status": "ok"' report.json; then
  tail -n 60 run.log
  echo "Camp walk failed (exit $status)"
  exit 1
fi
if ! grep -q 'Insert instance layer "VK_LAYER_KHRONOS_validation"' run.log; then
  echo "The Khronos validation layer was not loaded"
  exit 1
fi
if grep -qiE 'Validation Error|VK_ERROR_VALIDATION_FAILED_EXT' run.log; then
  grep -iE -m 20 'Validation Error|VK_ERROR_VALIDATION_FAILED_EXT' run.log
  echo "Vulkan validation found errors"
  exit 1
fi

# A drawn scene: at least a quarter of the pixels differ from the commonest
# colour, in many colours (a cleared or one-colour frame fails both).
python3 - camp.png <<'EOF'
import json
import sys
from collections import Counter
from PIL import Image

with open("report.json", encoding="utf-8") as report:
    graphics = json.load(report)["scenes"][0]["state"]["graphics"]
if graphics["schema"] != "kin.graphics3d/1" or graphics["requested"] != "auto":
    sys.exit("Missing default graphics diagnostics")
if graphics["software"] and graphics["selected"] != "low":
    sys.exit("Software rendering should start on Low")
if not 1 <= graphics["rendered_samples"] <= graphics["view_samples"] <= graphics["selected_samples"]:
    sys.exit("Invalid graphics sample counts")
if graphics["rendered_samples"] < graphics["target_samples"] and not graphics.get("sample_fallback"):
    sys.exit("Missing graphics fallback reason")

image = Image.open(sys.argv[1]).convert("RGB")
pixels = list(image.getdata())
colours = Counter(pixels)
_, commonest = colours.most_common(1)[0]
other = 1 - commonest / len(pixels)
print(f"{image.width}x{image.height}: {len(colours)} colours, {other:.0%} of pixels not the commonest")
if other < 0.25 or len(colours) < 256:
    sys.exit("The last frame does not show a scene")
EOF
test -f "${game}licenses/SDL.txt"
echo "Camp walk ran from $work/$game"
