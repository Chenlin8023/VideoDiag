#!/usr/bin/env python3
"""VideoDiag deb 终审（纯静态解析，Windows 上可直接跑；Windows 的 rea 不能分析 Mach-O）。

检查项：
  1. 全部文件属主 root/root，维护脚本 755 且无 CR；
  2. control 的 Version / Architecture / Depends；
  3. tweak dylib 是 FAT arm64+arm64e，substrate 依赖必须是
     @loader_path/.jbroot/usr/lib/libsubstrate.dylib（roothide 原生包硬规则，AGENTS.md 9），
     不得出现 /Frameworks/CydiaSubstrate.framework；
  4. filter / launchd plist 内容（launchd plist 不得再有 StandardOutPath）。

用法: python -I tools/audit_deb.py <deb> [--json]
退出码 0=通过，1=有失败项。
"""
import io
import json
import plistlib
import struct
import sys
import tarfile

FAILS = []
NOTES = []


def fail(msg):
    FAILS.append(msg)


def note(msg):
    NOTES.append(msg)


def ar_members(data):
    if not data.startswith(b"!<arch>\n"):
        raise SystemExit("not an ar archive")
    off = 8
    while off + 60 <= len(data):
        hdr = data[off:off + 60]
        name = hdr[0:16].decode("ascii", "replace").strip().rstrip("/")
        size = int(hdr[48:58].decode("ascii", "replace").strip())
        yield name, data[off + 60:off + 60 + size]
        off += 60 + size + (size & 1)


def fat_slices(binary):
    magic = struct.unpack(">I", binary[:4])[0]
    if magic == 0xCAFEBABE:
        n = struct.unpack(">I", binary[4:8])[0]
        for i in range(n):
            cpu, sub, off, size, _align = struct.unpack(">IIIII", binary[8 + 20 * i:28 + 20 * i])
            yield ("arm64e" if sub & 0x80000000 else "arm64") if cpu == 0x0100000C else hex(cpu), binary[off:off + size]
    elif magic == 0xFEEDFACF:
        cpu = struct.unpack("<I", binary[4:8])[0]
        sub = struct.unpack("<I", binary[8:12])[0]
        yield ("arm64e" if sub & 0x80000000 else "arm64") if cpu == 0x0100000C else hex(cpu), binary


def load_dylibs(slice_):
    """返回 (install_name, [依赖 install name 列表])。"""
    ncmds = struct.unpack("<I", slice_[16:20])[0]
    off = 32
    ident, deps = None, []
    for _ in range(ncmds):
        cmd, size = struct.unpack("<II", slice_[off:off + 8])
        body = slice_[off + 8:off + size]
        if cmd in (0xC, 0x18, 0x80000018, 0x8000001F, 0x80000023, 0x20):   # LOAD / WEAK / REEXPORT / UPWARD / LAZY
            noff = struct.unpack("<I", body[:4])[0]
            deps.append(body[noff:].split(b"\0", 1)[0].decode("utf-8", "replace"))
        elif cmd == 0xD:                                                     # ID_DYLIB
            noff = struct.unpack("<I", body[:4])[0]
            ident = body[noff:].split(b"\0", 1)[0].decode("utf-8", "replace")
        off += size
    return ident, deps


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    as_json = "--json" in sys.argv
    if len(args) != 1:
        raise SystemExit(__doc__)
    data = open(args[0], "rb").read()

    control = None
    files = {}
    for name, body in ar_members(data):
        if name.startswith("control.tar"):
            tf = tarfile.open(fileobj=io.BytesIO(body))
            for m in tf.getmembers():
                if m.isfile():
                    b = tf.extractfile(m).read()
                    control = b.decode("utf-8", "replace") if m.name.endswith("control") else control
                    files["DEBIAN/" + m.name.lstrip("./")] = (m, b)
        elif name.startswith("data.tar"):
            tf = tarfile.open(fileobj=io.BytesIO(body))
            for m in tf.getmembers():
                if m.isfile():
                    files[m.name.lstrip("./")] = (m, tf.extractfile(m).read())

    if control is None:
        fail("control.tar missing or unreadable")
    else:
        fields = dict((l.split(":", 1)[0].strip(), l.split(":", 1)[1].strip())
                      for l in control.splitlines() if ":" in l and not l.startswith(" "))
        note("Version=%s Architecture=%s" % (fields.get("Version"), fields.get("Architecture")))
        note("Depends=%s" % fields.get("Depends"))
        if fields.get("Architecture") != "iphoneos-arm64e":
            fail("Architecture is not iphoneos-arm64e")
        if "+build." not in fields.get("Version", ""):
            fail("Version has no +build.N (CI version bump missing)")

    for path, (m, _b) in sorted(files.items()):
        who = "%s/%s" % (m.uname or m.uid, m.gname or m.gid)
        if who != "root/root":
            fail("owner %s on %s" % (who, path))
        mode = oct(m.mode & 0o777)
        if path.startswith("DEBIAN/"):
            if path.endswith(("postinst", "prerm", "postrm", "preinst")):
                if m.mode & 0o111 != 0o111:
                    fail("%s not executable (%s)" % (path, mode))
                if b"\r" in _b:
                    fail("%s contains CR" % path)
        if path.endswith(".dylib") or path.endswith("/videodiagd"):
            if m.mode & 0o111 == 0:
                fail("%s not executable (%s)" % (path, mode))

    tweak = [p for p in files if p.endswith("/MobileSubstrate/DynamicLibraries/VideoDiag.dylib")]
    if not tweak:
        fail("VideoDiag.dylib missing")
    else:
        for arch, sl in fat_slices(files[tweak[0]][1]):
            ident, deps = load_dylibs(sl)
            note("VideoDiag.dylib [%s] id=%s" % (arch, ident))
            if not any("jbroot/usr/lib/libsubstrate.dylib" in d for d in deps):
                fail("[%s] does not link @loader_path/.jbroot/usr/lib/libsubstrate.dylib" % arch)
            if any("CydiaSubstrate.framework" in d for d in deps):
                fail("[%s] links /Frameworks/CydiaSubstrate.framework (unresolvable on RootHide)" % arch)
            for d in deps:
                if d.startswith("/"):
                    note("   [%s] absolute dep: %s" % (arch, d))
        archs = sorted(a for a, _ in fat_slices(files[tweak[0]][1]))
        if archs != ["arm64", "arm64e"]:
            fail("VideoDiag.dylib slices = %s (need arm64 + arm64e)" % archs)

    filt = [p for p in files if p.endswith("/MobileSubstrate/DynamicLibraries/VideoDiag.plist")]
    if filt:
        try:
            fl = plistlib.loads(files[filt[0]][1])
            bundles = fl.get("Filter", {}).get("Bundles", [])
            note("filter bundles=%s mode=%s" % (bundles, fl.get("Filter", {}).get("Mode")))
            if "com.apple.mobileslideshow" not in bundles:
                fail("filter missing com.apple.mobileslideshow")
            if any("mqq" in b for b in bundles):
                fail("filter still injects QQ (com.tencent.mqq)")
        except Exception as e:  # noqa: BLE001
            fail("filter plist unreadable: %s" % e)
    else:
        fail("filter plist missing")

    ld = [p for p in files if p.endswith("/LaunchDaemons/com.chenlin8023.videodiagd.plist")]
    if ld:
        try:
            lp = plistlib.loads(files[ld[0]][1])
            note("launchd plist keys=%s" % sorted(lp.keys()))
            if "StandardOutPath" in lp or "StandardErrorPath" in lp:
                fail("launchd plist still has StandardOut/ErrorPath (gets rewritten into jbroot)")
            if lp.get("UserName") != "root" or not lp.get("KeepAlive"):
                fail("launchd plist UserName/KeepAlive wrong")
        except Exception as e:  # noqa: BLE001
            fail("launchd plist unreadable: %s" % e)
    else:
        fail("launchd plist missing")

    out = {"pass": not FAILS, "fails": FAILS, "notes": NOTES,
           "files": ["%s %s %s" % (oct(m.mode & 0o777), "%s/%s" % (m.uname or m.uid, m.gname or m.gid), p)
                     for p, (m, _b) in sorted(files.items())]}
    if as_json:
        print(json.dumps(out, ensure_ascii=False, indent=1))
    else:
        for line in NOTES:
            print("  note:", line)
        for line in out["files"]:
            print("  file:", line)
        if FAILS:
            for line in FAILS:
                print("  FAIL:", line)
            print("AUDIT FAILED (%d)" % len(FAILS))
            return 1
        print("AUDIT PASS")
    return 0 if not FAILS else 1


if __name__ == "__main__":
    sys.exit(main())
