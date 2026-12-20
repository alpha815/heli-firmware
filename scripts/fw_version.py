# fw_version.py
# PlatformIO post-link script: stamps version, project name and build time into the app
# descriptor (esp_app_desc_t), replacing the prebuilt Arduino core's values.
#
# Version comes from custom_fw_version in platformio.ini plus git state:
#   0.4.0                    HEAD tagged v0.4.0, clean tree (release)
#   0.4.0+1a2b3c4            any other commit
#   0.4.0+1a2b3c4.dirty      uncommitted changes (here or in the GUI under .pio/libdeps)
#
# Usage (platformio.ini):  extra_scripts = post:scripts/fw_version.py

import json
import os
import struct
import subprocess
import time

Import("env")  # noqa: F821 (SCons)

PROJECT_NAME = "helia"
APPDESC_MAGIC = 0xABCD5432
# esp_app_desc_t (esp_app_format/include/esp_app_desc.h)
OFF_VERSION, LEN_VERSION = 16, 32
OFF_PROJECT, LEN_PROJECT = 48, 32
OFF_TIME, LEN_TIME = 80, 16
OFF_DATE, LEN_DATE = 96, 16
OFF_ELF_SHA = 144
APPDESC_IMAGE_OFFSET = 0x20  # the descriptor's place in the image: after the image and segment headers


def git(args, cwd):
    try:
        return subprocess.run(["git"] + args, cwd=cwd, capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return None


def dirty(cwd):
    out = git(["status", "--porcelain", "--untracked-files=no"], cwd)
    return bool(out)


def gui_dir(env):
    return os.path.join(env.subst("$PROJECT_LIBDEPS_DIR"), env.subst("$PIOENV"), "helia-gui")


def gui_version(env):
    gui = gui_dir(env)
    try:
        with open(os.path.join(gui, "library.json")) as f:
            v = json.load(f).get("version", "?")
    except (OSError, ValueError):
        return "not installed"
    head = git(["rev-parse", "--short=7", "HEAD"], gui) if os.path.exists(os.path.join(gui, ".git")) else None
    return v + (" (" + head + ")" if head else "")


def version_string(env):
    number = env.GetProjectOption("custom_fw_version", "").strip()
    if not number:
        raise SystemExit("fw_version.py: set custom_fw_version in platformio.ini")
    root = env.subst("$PROJECT_DIR")
    head = git(["rev-parse", "--short=7", "HEAD"], root)
    if head is None:
        return number + "+nogit"
    gui = gui_dir(env)
    unclean = dirty(root) or (os.path.exists(os.path.join(gui, ".git")) and dirty(gui))
    tags = (git(["tag", "--points-at", "HEAD"], root) or "").split()
    if "v" + number in tags and not unclean:
        v = number
    else:
        v = number + "+" + head + (".dirty" if unclean else "")
    if len(v) >= LEN_VERSION:
        raise SystemExit("fw_version.py: version '%s' is longer than %d characters" % (v, LEN_VERSION - 1))
    return v


def section_offset(data, name):
    """File offset of an ELF32 section by name."""
    if data[:4] != b"\x7fELF" or data[4] != 1:
        raise SystemExit("fw_version.py: not an ELF32 file")
    e_shoff, = struct.unpack_from("<I", data, 0x20)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x2E)
    def sh(i):
        return struct.unpack_from("<IIIIIIIIII", data, e_shoff + i * e_shentsize)
    strtab = sh(e_shstrndx)[4]
    for i in range(e_shnum):
        s = sh(i)
        n = data[strtab + s[0]:data.index(b"\0", strtab + s[0])].decode()
        if n == name:
            return s[4]
    raise SystemExit("fw_version.py: no %s section in the ELF" % name)


def put(buf, off, size, text):
    raw = text.encode()[: size - 1]
    buf[off:off + size] = raw + b"\0" * (size - len(raw))


def stamp(target, source, env):
    path = str(target[0])
    with open(path, "rb") as f:
        data = bytearray(f.read())
    base = section_offset(data, ".flash.appdesc")
    magic, = struct.unpack_from("<I", data, base)
    if magic != APPDESC_MAGIC:
        raise SystemExit("fw_version.py: .flash.appdesc does not start with the descriptor's magic word")
    now = time.localtime()
    put(data, base + OFF_VERSION, LEN_VERSION, VERSION)
    put(data, base + OFF_PROJECT, LEN_PROJECT, PROJECT_NAME)
    put(data, base + OFF_TIME, LEN_TIME, time.strftime("%H:%M:%S", now))
    put(data, base + OFF_DATE, LEN_DATE, time.strftime("%b %d %Y", now))
    with open(path, "wb") as f:
        f.write(data)
    print("Firmware version %s (%s), GUI %s" % (VERSION, PROJECT_NAME, gui_version(env)))


VERSION = version_string(env)
elf = os.path.join(env.subst("$BUILD_DIR"), env.subst("${PROGNAME}.elf"))
env.AddPostAction(elf, stamp)
# A new version string (another commit, now dirty or clean) links again, so it is stamped.
env.Depends(elf, env.Value(VERSION))
# esptool writes the ELF's SHA-256 into the descriptor of the .bin.
env.Append(ELF2BINFLAGS=["--elf-sha256-offset", hex(APPDESC_IMAGE_OFFSET + OFF_ELF_SHA)])
