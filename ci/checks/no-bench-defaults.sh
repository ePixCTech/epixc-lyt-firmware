#!/bin/bash
# The release image carries no bench defaults. Run by ci/build.sh:  ci/checks/no-bench-defaults.sh <env>
#
# Release-shaped images must carry none of the bench conveniences (audit B2, pairing v2):
# WLED_DEBUG (it printed MQTT payloads to the UART), the dev hotspot password, the bench API
# address, and plaintext MQTT. The bench values are not in the repo (PixC_V1_dev reads them from
# the shell), so the env's resolved build flags must name none of the bench defines, and the
# binary must hold none of the bench strings (and the bench values, when the shell has them).
#
# Taken from .github/workflows/epixc-firmware.yaml (removed 2026-10-26: the box builds), where it
# ran on the release-shaped target only, as here. Changed only where it read GitHub's variables:
# the env is the first argument, and the strings are read before they are matched (below). The
# verifyRollbackLater half of that step is ci/checks/rollback-later.sh.
set -euo pipefail
. "$(dirname "$0")/nm.sh"
bad=0
# Read first, then matched: `strings | grep -q` under pipefail fails when grep stops at the first
# match and strings is cut off, which read as "not found" (in the workflow too).
STRINGS=$(strings "$BIN")
FLAGS=$("${PIO:-pio}" project config --json-output | python3 -c '
import json, sys
env = dict(dict(json.load(sys.stdin))[sys.argv[1]])
print(" ".join(env.get("build_flags", [])))' "env:$ENV_NAME")
for d in PIXC_DEV_AP_PSK PIXC_API_HOST PIXC_DEV_FORCE_MQTT_PORT WLED_DEBUG EPIXC_ALLOW_PLAINTEXT_PROVISION EPIXC_ALLOW_PLAINTEXT_MQTT EPIXC_OTA_UNSIGNED_DEV_BUILD; do
  if grep -qw -- "-D *$d" <<<"$FLAGS" || grep -qw -- "-D$d" <<<"$FLAGS"; then echo "error: env $ENV_NAME defines bench flag $d"; bad=1; fi
done
for s in "MQTT msg:" "wled1234" "wledota" ${PIXC_DEV_AP_PSK:+"$PIXC_DEV_AP_PSK"} ${PIXC_BENCH_HOST:+"$PIXC_BENCH_HOST"}; do
  if grep -qF "$s" <<<"$STRINGS"; then echo "error: release image contains a bench string"; bad=1; fi
done
[ "$bad" -eq 0 ] && echo "release image carries no bench defaults"
exit $bad
