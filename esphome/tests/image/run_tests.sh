#!/usr/bin/env bash
# Host tests of the image pipeline (alignment, rotation, resize). Needs python3 with Pillow.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
COMPONENT="$ROOT/esphome/components/ai_on_the_edge"
BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT
mkdir "$BUILD/data"
cp "$HERE/data/reference.jpg" "$BUILD/"
python3 -I "$HERE/make_test_images.py" "$HERE/data" "$BUILD/data"
${CXX:-g++} -std=gnu++17 -O2 -Wall -I"$COMPONENT" "$HERE/test_image.cpp" "$COMPONENT/image.cpp" "$COMPONENT/parallel.cpp" -o "$BUILD/test_image"
"$BUILD/test_image" "$BUILD/data"
