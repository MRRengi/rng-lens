#!/usr/bin/env bash
# Downloads what background blur and auto-frame need into third_party/vision:
#   ONNX Runtime 1.20.1 (MIT, NuGet package Microsoft.ML.OnnxRuntime) for Windows and Linux, PP-HumanSeg (Apache-2.0) and YuNet (MIT) from opencv_zoo.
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
# ONNX Runtime from Microsoft's NuGet package (the GitHub release assets for 1.20.1 now answer 404).
getzip ort.nupkg "https://www.nuget.org/api/v2/package/Microsoft.ML.OnnxRuntime/$ORT"
if [ ! -f win/onnxruntime.dll ]; then
  unzip -qjo ort.nupkg "runtimes/win-x64/native/onnxruntime.dll" -d win
fi
if [ ! -f linux/libonnxruntime.so.1 ]; then
  unzip -qjo ort.nupkg "runtimes/linux-x64/native/libonnxruntime.so" -d linux
  mv -f linux/libonnxruntime.so linux/libonnxruntime.so.1
fi
LIC="$(unzip -Z1 ort.nupkg | grep -i -m1 '^license' || true)"
if [ -n "$LIC" ]; then unzip -p ort.nupkg "$LIC" > win/LICENSE; fi
if [ ! -s win/LICENSE ]; then
  cat > win/LICENSE <<'MIT'
MIT License

Copyright (c) Microsoft Corporation

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
MIT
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
