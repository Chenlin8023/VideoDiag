#!/usr/bin/env python3
"""VideoDiag 出包内容自证：确认 deb 里的守护/注入层确实是「这一版」的代码。

audit_deb.py 查的是形态（属主/权限/切片/链接）；这个脚本查内容——把守护二进制和 tweak dylib
从 deb 里取出来（纯内存解包，不落盘），核对：
  1. 守护 videodiagd 两个切片里都嵌着版本串 0.1.0+build.N；
  2. 守护里能找到这一版新增的日志标记（[watchdog] / [fdscan] / [agg] 第 … 轮 / 回放），
     以及 **找不到** 已删除的旧标记（build.9 的 "sampler.log 消失"）——防止拿错包；
  3. tweak dylib 里嵌着同一版本串，且新/旧探针标记符合预期（[auth] 行 = build.10 起才有）。
  可选 --prev <上一版 deb>：逐字节比较两版的 tweak dylib，报告差异数（注入层未改的版本应只有
  版本串 + 代码签名/UUID 级别的差异）。

用法: python -I tools/verify_deb_content.py <deb> [--expect build.N] [--prev <旧deb>]
退出码 0 = 通过。
"""
import io
import lzma
import struct
import sys
import tarfile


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


def data_members(deb):
    for name, body in ar_members(deb):
        if name.startswith("data.tar"):
            tf = tarfile.open(fileobj=io.BytesIO(body))
            for m in tf.getmembers():
                if m.isfile():
                    yield m.name.lstrip("./"), tf.extractfile(m).read()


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


FAILS = []


def need(cond, msg):
    print(("  ok:   " if cond else "  FAIL: ") + msg)
    if not cond:
        FAILS.append(msg)


def main():
    args = [a for a in sys.argv[1:]]
    deb_path = args[0] if args and not args[0].startswith("--") else None
    expect = None
    prev = None
    if "--expect" in args:
        expect = args[args.index("--expect") + 1]
    if "--prev" in args:
        prev = args[args.index("--prev") + 1]
    if not deb_path:
        raise SystemExit(__doc__)

    files = dict(data_members(open(deb_path, "rb").read()))
    daemon = files.get("usr/libexec/videodiagd")
    tweak = files.get("Library/MobileSubstrate/DynamicLibraries/VideoDiag.dylib")
    need(daemon is not None, "deb 内含 usr/libexec/videodiagd")
    need(tweak is not None, "deb 内含 VideoDiag.dylib")
    if not daemon or not tweak:
        return 1
    if not expect:
        import re
        m = re.search(rb"0\.1\.0\+build\.\d+", daemon)
        expect = m.group(0).decode() if m else "0.1.0+build.?"
    ver = expect.encode()
    print("expect version:", expect)

    print("守护 videodiagd：")
    for arch, sl in fat_slices(daemon):
        need(ver in sl, "[%s] 嵌有版本串" % arch)
    for marker in ("[watchdog]", "[fdscan]", "[agg] 第", "回放结束", ".watchdog", "在用的日志源"):
        need(marker.encode() in daemon, "含新标记 %s" % marker)
    need("sampler.log 消失".encode() not in daemon, "不含 build.9 的旧标记「sampler.log 消失」（死锁那行已删除）")

    print("注入层 VideoDiag.dylib：")
    for arch, sl in fat_slices(tweak):
        need(ver in sl, "[%s] 嵌有版本串" % arch)
    # ObjC 字面量含中文时 clang 存成 UTF-16（__ustring），所以两种编码都查
    auth_u16 = "[auth]".encode("utf-16-le")
    need(b"[auth]" in tweak or auth_u16 in tweak, "含 [auth] 行（build.10 起）")
    need(b"AVFileTypeMPEG4" in tweak, "探针引用 AVFileTypeMPEG4（build.10 起的探针修复）")

    if prev:
        pfiles = dict(data_members(open(prev, "rb").read()))
        ptweak = pfiles.get("Library/MobileSubstrate/DynamicLibraries/VideoDiag.dylib")
        need(ptweak is not None, "上一版 deb 内含 VideoDiag.dylib")
        if ptweak:
            if len(ptweak) == len(tweak):
                diff = sum(1 for a, b in zip(ptweak, tweak) if a != b)
                print("  info: 与上一版 tweak dylib 等长（%d B），差异字节 %d" % (len(tweak), diff))
            else:
                print("  info: 与上一版 tweak dylib 长度不同（%d vs %d B）" % (len(ptweak), len(tweak)))

    print("VERIFY %s" % ("PASS" if not FAILS else "FAILED (%d)" % len(FAILS)))
    return 0 if not FAILS else 1


if __name__ == "__main__":
    sys.exit(main())
