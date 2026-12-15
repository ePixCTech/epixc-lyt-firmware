#!/bin/bash
# The settings PIN stays dead in an ePixC build: PIXC_UNLOCKED is false under PIXC_LAN_AUTH, and the
# JSON "pin" check (checkSettingsPIN) is compiled only in the branch that is not PIXC_LAN_AUTH.
# Run by ci/test.sh:  ci/checks/pin-gated.sh [repo root]
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/../.." && pwd)}"
python3 - "$root" <<'PY'
import re, sys
root = sys.argv[1]

fcn = open(root + "/wled00/fcn_declare.h").read()
if not re.search(r"^#ifdef PIXC_LAN_AUTH[ \t]*\n#define PIXC_UNLOCKED\(req\) false[ \t]*\n#else\b", fcn, re.M):
    sys.exit("error: wled00/fcn_declare.h: PIXC_UNLOCKED is not false under PIXC_LAN_AUTH; the settings PIN would unlock")

lines = open(root + "/wled00/wled_server.cpp").read().split("\n")
hits = [i for i, l in enumerate(lines) if 'checkSettingsPIN(root["pin"]' in l]
if len(hits) != 1:
    sys.exit("error: wled00/wled_server.cpp: expected one checkSettingsPIN(root[\"pin\"]) call, found %d" % len(hits))
stack = []
for l in lines[:hits[0]]:
    m = re.match(r"\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b\s*(.*)", l)
    if not m:
        continue
    d, rest = m.group(1), m.group(2).strip()
    if d in ("if", "ifdef", "ifndef"):
        stack.append(("%s %s" % (d, rest), False))
    elif d == "else":
        stack[-1] = (stack[-1][0], True)
    elif d == "elif":
        stack[-1] = (stack[-1][0], False)
    else:
        stack.pop()
if stack[-1] != ("ifdef PIXC_LAN_AUTH", True):
    sys.exit("error: wled00/wled_server.cpp: checkSettingsPIN(root[\"pin\"]) is not in the #else of #ifdef PIXC_LAN_AUTH")
print("the settings PIN is dead in an ePixC build (PIXC_UNLOCKED false, checkSettingsPIN outside the LAN gate)")
PY
