#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/.."
bash ci/test.sh
out="$(mktemp -d)"
trap 'rm -rf "$out"' EXIT
bash ci/build.sh "$out/image"
