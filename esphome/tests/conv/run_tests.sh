#!/usr/bin/env bash
# Host test of the convolution kernel against the TFLite reference.
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
COMPONENT="$(cd "$HERE/../../components/ai_on_the_edge" && pwd)"
BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT
${CXX:-g++} -std=gnu++17 -O2 -Wall -Wextra -fsanitize=address,undefined -I"$COMPONENT" "$HERE/test_conv.cpp" \
  "$COMPONENT/conv.cpp" "$COMPONENT/parallel.cpp" -o "$BUILD/test_conv"
"$BUILD/test_conv"
