#!/usr/bin/env python3
"""cpio.py — 纯 Python 的 newc(cpio "070701") 打包/解包，替代系统 cpio。

存在的理由：这台构建机上的 cpio / busybox-static / qemu 会被环境回收
（实测 apt 源里连候选都没有），一旦缺失就打不出镜像（曾经因此产出
20 字节的空 gzip 并被 QEMU 直接忽略）。所以打包链路不能依赖系统 cpio。

用法：
  cpio.py mk  <目录> <输出.cpio(.gz)>     # 目录树 -> newc（.gz 结尾自动 gzip）
  cpio.py un  <输入.cpio(.gz)> <输出目录>  # newc -> 目录树
  cpio.py ls  <输入.cpio(.gz)>            # 列内容（名字 大小 模式）
"""
import os
import sys
import gzip
import stat

HDR = b"070701"
MAGIC_BIG = b"\xc7\x71"   # 旧二进制格式，这里只做识别并报错


def _read_all(path):
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] == b"\x1f\x8b":
        data = gzip.decompress(data)
    return data


def _entries(data):
    off = 0
    while off + 110 <= len(data):
        if data[off:off + 6] != HDR:
            if data[off:off + 2] == MAGIC_BIG:
                raise SystemExit("二进制 cpio 格式不支持（请用 newc）")
            break
        fields = [int(data[off + 6 + i * 8: off + 6 + (i + 1) * 8], 16) for i in range(13)]
        ino, mode, uid, gid, nlink, mtime, size = fields[0:7]
        devmajor, devminor, rdevmajor, rdevminor, namesize, check = fields[7:13]
        name = data[off + 110: off + 110 + namesize - 1].decode("utf-8", "surrogateescape")
        hdr_end = off + 110 + namesize
        hdr_end = (hdr_end + 3) & ~3
        yield name, mode, mtime, data[hdr_end: hdr_end + size]
        data_off = (hdr_end + size + 3) & ~3
        off = data_off
        if name == "TRAILER!!!":
            break


def do_ls(path):
    for name, mode, mtime, body in _entries(_read_all(path)):
        print(f"{stat.S_IFMT(mode):o} {len(body):9d} {name}")


def do_un(path, outdir):
    for name, mode, mtime, body in _entries(_read_all(path)):
        if name == "TRAILER!!!":
            break
        dst = os.path.join(outdir, name.lstrip("./") if name != "." else "")
        if stat.S_ISDIR(mode):
            os.makedirs(dst, exist_ok=True)
        elif stat.S_ISLNK(mode):
            os.makedirs(os.path.dirname(dst), exist_ok=True)
            os.symlink(body.decode(), dst)
        else:
            os.makedirs(os.path.dirname(dst) or outdir, exist_ok=True)
            with open(dst, "wb") as f:
                f.write(body)
            os.chmod(dst, stat.S_IMODE(mode))
    print(f"解出到 {outdir}")


def _hdr(name, size, mode, ino, mtime):
    namesize = len(name.encode()) + 1
    fields = [ino, mode, 0, 0, 1 if not stat.S_ISDIR(mode) else 2, mtime,
              size, 0, 0, 0, 0, namesize, 0]
    hdr = HDR + b"".join(b"%08X" % f for f in fields) + name.encode() + b"\0"
    pad = (-len(hdr)) % 4
    return hdr + b"\0" * pad


def do_mk(srcdir, outpath):
    entries = []
    ino = 1
    for root, dirs, files in os.walk(srcdir, followlinks=False):
        dirs.sort()
        files.sort()
        rel = os.path.relpath(root, srcdir)
        name = "." if rel == "." else "." + root[len(srcdir):]
        entries.append((name, stat.S_IFDIR | 0o755, b"", True))
        for f in files:
            p = os.path.join(root, f)
            st = os.lstat(p)
            if stat.S_ISLNK(st.st_mode):
                entries.append((name + "/" + f, stat.S_IFLNK | 0o777,
                                os.readlink(p).encode(), False))
            elif stat.S_ISREG(st.st_mode):
                with open(p, "rb") as fh:
                    body = fh.read()
                entries.append((name + "/" + f, stat.S_IFREG | stat.S_IMODE(st.st_mode),
                                body, False))
    blobs = []
    for name, mode, body, isdir in entries:
        blobs.append(_hdr(name, 0 if isdir else len(body), mode, ino, 0))
        ino += 1
        if not isdir:
            blobs.append(body)
            blobs.append(b"\0" * ((-len(body)) % 4))
    blobs.append(_hdr("TRAILER!!!", 0, 0, 0, 0))
    data = b"".join(blobs)
    if outpath.endswith(".gz"):
        with open(outpath, "wb") as f:
            with gzip.GzipFile(fileobj=f, mode="wb", compresslevel=1) as gz:
                gz.write(data)
    else:
        with open(outpath, "wb") as f:
            f.write(data)
    print(f"{outpath}: {len(data)} bytes uncompressed, {os.path.getsize(outpath)} on disk")


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    cmd = sys.argv[1]
    if cmd == "mk":
        do_mk(sys.argv[2], sys.argv[3])
    elif cmd == "un":
        do_un(sys.argv[2], sys.argv[3])
    elif cmd == "ls":
        do_ls(sys.argv[2])
    else:
        print(__doc__)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())
