#!/usr/bin/env bash
# Downloads what background blur and auto-frame need into third_party/vision:
#   ONNX Runtime 1.20.1 (MIT) for Windows and Linux, PP-HumanSeg (Apache-2.0) and YuNet (MIT) from opencv_zoo.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
V="$ROOT/third_party/vision"
ORT=1.20.1
mkdir -p "$V/models" "$V/win" "$V/linux"
cd "$V"
get() { curl -fsSL --retry 3 --retry-delay 5 -o "$1" "$2"; }
# Download an archive and check it really is one: a failed download used to reach unzip and break the build.
getzip() { get "$1" "$2" && unzip -tq "$1" >/dev/null 2>&1 || { echo "not a zip: $2 ($(wc -c < "$1" 2>/dev/null) bytes)"; rm -f "$1"; return 1; }; }
gettgz() { get "$1" "$2" && tar tzf "$1" >/dev/null 2>&1 || { echo "not a tgz: $2 ($(wc -c < "$1" 2>/dev/null) bytes)"; rm -f "$1"; return 1; }; }
# The same native libraries ship in Microsoft's NuGet package: the fallback when the GitHub release download fails.
nuget() { [ -f ort.nupkg ] || getzip ort.nupkg "https://www.nuget.org/api/v2/package/Microsoft.ML.OnnxRuntime/$ORT"; }
if [ ! -f win/onnxruntime.dll ]; then
  if getzip ort-win.zip "https://github.com/microsoft/onnxruntime/releases/download/v$ORT/onnxruntime-win-x64-$ORT.zip"; then
    unzip -qjo ort-win.zip "onnxruntime-win-x64-$ORT/lib/onnxruntime.dll" "onnxruntime-win-x64-$ORT/LICENSE" -d win
    rm ort-win.zip
  else
    nuget
    unzip -qjo ort.nupkg "runtimes/win-x64/native/onnxruntime.dll" "LICENSE.txt" -d win
    mv -f win/LICENSE.txt win/LICENSE
  fi
fi
if [ ! -f linux/libonnxruntime.so.1 ]; then
  if gettgz ort-linux.tgz "https://github.com/microsoft/onnxruntime/releases/download/v$ORT/onnxruntime-linux-x64-$ORT.tgz"; then
    tar xzf ort-linux.tgz
    cp "onnxruntime-linux-x64-$ORT/lib/libonnxruntime.so.$ORT" linux/libonnxruntime.so.1
    rm -rf "onnxruntime-linux-x64-$ORT" ort-linux.tgz
  else
    nuget
    unzip -qjo ort.nupkg "runtimes/linux-x64/native/libonnxruntime.so" -d linux
    mv -f linux/libonnxruntime.so linux/libonnxruntime.so.1
  fi
fi
rm -f ort.nupkg
Z=https://media.githubusercontent.com/media/opencv/opencv_zoo/main/models
[ -f models/human_segmentation_pphumanseg_2023mar.onnx ] || \
  get models/human_segmentation_pphumanseg_2023mar.onnx "$Z/human_segmentation_pphumanseg/human_segmentation_pphumanseg_2023mar.onnx"
[ -f models/face_detection_yunet_2023mar.onnx ] || \
  get models/face_detection_yunet_2023mar.onnx "$Z/face_detection_yunet/face_detection_yunet_2023mar.onnx"
cat > models/LICENSES.txt <<'EOF'
human_segmentation_pphumanseg_2023mar.onnx - PP-HumanSeg (PaddleSeg), Apache License 2.0, via opencv_zoo
face_detection_yunet_2023mar.onnx - YuNet (Shiqi Yu et al.), MIT License, via opencv_zoo
EOF
ls -la win linux models
