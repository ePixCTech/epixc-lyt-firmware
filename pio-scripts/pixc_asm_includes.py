# ESP32-S3 RMT driver: wled00/src/WLEDpixelBus/ESP32RmtHI.S includes ESP-IDF headers (esp_idf_version.h,
# sdkconfig.h, xtensa and soc headers). The project's assembler step gets no SDK include paths, so it gets
# the framework's own list (flags/includes, the paths its libraries are built with). Assembler only.
# shortcut: reads the framework's flags/includes, not a pinned copy; a framework that moves the list breaks
# the build loudly (the assert), which is the point.
Import("env")
import os

fw = env.PioPlatform().get_package_dir("framework-arduinoespressif32-esp32s3-libs")
assert fw and os.path.isdir(fw), "framework-arduinoespressif32-esp32s3-libs is not installed"
root = os.path.join(fw, "include")
with open(os.path.join(fw, "flags", "includes")) as fh:
    toks = fh.read().split()
dirs = [os.path.join(root, toks[i + 1]) for i in range(len(toks) - 1) if toks[i] == "-iwithprefixbefore"]
dirs = [d for d in dirs if os.path.isdir(d)]
dirs.append(os.path.join(fw, "qio_opi", "include"))
assert len(dirs) > 10, "the framework's include list changed shape"
env.Append(ASPPFLAGS=["-I" + d for d in dirs])
