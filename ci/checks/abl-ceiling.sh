#!/bin/bash
# The LED power ceiling: the ABL default must be the PIXC_ABL_CEILING_MA the firmware clamps to,
# and that may not exceed 4500 mA (the 5 A supply less margin). Run by ci/test.sh:
#   ci/checks/abl-ceiling.sh [platformio_override.ini]
set -euo pipefail
cd "$(dirname "$0")/../.."
ini="${1:-platformio_override.ini}"
abl=$(sed -nE 's/^[[:space:]]*-D ABL_MILLIAMPS_DEFAULT=([0-9]+)[[:space:]]*$/\1/p' "$ini")
ceiling=$(sed -nE 's/^[[:space:]]*-D PIXC_ABL_CEILING_MA=([0-9]+)[[:space:]]*$/\1/p' "$ini")
[[ $(printf '%s\n' "$abl" | grep -c .) -eq 1 && $(printf '%s\n' "$ceiling" | grep -c .) -eq 1 ]] || {
  echo "error: $ini must set ABL_MILLIAMPS_DEFAULT and PIXC_ABL_CEILING_MA once each"; exit 1; }
[[ "$abl" == "$ceiling" ]] || {
  echo "error: ABL_MILLIAMPS_DEFAULT=$abl differs from PIXC_ABL_CEILING_MA=$ceiling"; exit 1; }
(( ceiling <= 4500 )) || { echo "error: PIXC_ABL_CEILING_MA=$ceiling is above 4500 mA"; exit 1; }
echo "the ABL ceiling is $ceiling mA (ABL default matches, at most 4500)"
