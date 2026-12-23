#!/bin/bash
# The box's pipeline runs this before it builds a tag: every
# check of the old workflow that needs no image. A failure stops the build. Needs a C++17 compiler,
# Python 3 and openssl; no PlatformIO. ci/build.sh runs the checks that read the image.
set -euo pipefail
cd "$(dirname "$0")/.."
step() { printf '\n==> %s\n' "$1"; }

step "host tests (test/pixc)";                     bash test/pixc/run.sh
step "claims still match the code they point at";  python3 tools/claims_evidence.py
step "the retired product name";                   python3 scripts/brand-check.py
step "the pinned CA roots";                        python3 ci/checks/ca-roots.py
step "the partition table holds the expected offsets"; python3 ci/checks/partition-table.py tools/WLED_ESP32_8MB_epixc.csv
step "the LED ceiling";                            ci/checks/abl-ceiling.sh
step "the safety guards are still called";         python3 ci/checks/guard-calls.py
step "the settings PIN stays dead";                ci/checks/pin-gated.sh
step "factory provision removes its NVS image";    python3 - tools/factory_provision.py <<'PY'
import contextlib, importlib.util, io, os, sys, tempfile
spec = importlib.util.spec_from_file_location("factory_provision", sys.argv[1])
fp = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fp)
tmp_nvs = os.path.join(tempfile.gettempdir(), "epixc_nvs_00ffeeddccbb.bin")

def fake_build(fail):
    def build(psk, huid, hw_rev, out_path):
        with open(out_path, "wb") as f:
            f.write(b"nvs")
        if fail:
            sys.exit("boom")
    return build

def run(extra, fail=False):
    fp.build_nvs = fake_build(fail)
    sys.argv = ["factory_provision.py", "--mac", "00ffeeddccbb", "--huid", "PIXC_TEST01",
                "--psk", "testpass1", "--no-flash"] + extra
    with contextlib.redirect_stdout(io.StringIO()):
        try:
            fp.main()
        except SystemExit:
            pass

run([])
assert not os.path.exists(tmp_nvs), "temp NVS image left after a run"
run([], fail=True)
assert not os.path.exists(tmp_nvs), "temp NVS image left after a failed build"
with tempfile.TemporaryDirectory() as d:
    kept = os.path.join(d, "nvs.bin")
    run(["--out", kept])
    assert os.path.exists(kept), "--out image was deleted"
print("factory_provision leaves no temp NVS image")
PY

# The release tooling's rule for a release's version. The version is
# WLED's versionString, the one every light reports; the tag is lyt-v<version> and the box checks that.
step "a version the console accepts"
version=$(python3 -c 'import json; print(json.load(open("package.json"))["version"])')
[[ "$version" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$ ]] || {
  echo "error: package.json version '$version' is not one the console accepts"; exit 1; }
echo "package.json says $version: the tag for it is lyt-v$version"
