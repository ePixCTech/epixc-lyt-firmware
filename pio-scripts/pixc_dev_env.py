# PixC_V1_dev reads its bench values from the shell, so the repo holds none of them.
# Stop the build when one is missing, rather than build a dev image with an empty value.
import os

Import("env")  # noqa: F821 (provided by PlatformIO/SCons)

missing = [v for v in ("PIXC_DEV_AP_PSK", "PIXC_BENCH_HOST") if not os.environ.get(v)]
if missing:
    raise SystemExit("error: PixC_V1_dev needs %s set in the shell (bench values are not in the repo)"
                     % ", ".join(missing))
