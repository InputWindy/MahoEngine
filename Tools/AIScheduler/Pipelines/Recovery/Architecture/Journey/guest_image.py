"""Build a pinned, game-free Linux runtime offline. No package installers run on the host."""
import argparse
from hashlib import sha256
import gzip
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile

from . import project as p
from .project import require

# These are tooling paths only. The system image has neither an init script nor a payload.
TOOLS = Path(os.environ.get("JOURNEY_LINUX", p.MAHO/"Build/freeze-linux")).absolute()
RUNTIME = p.MAHO/"Build/JourneyGuest/runtime.cpio"
RUNTIME_SHA = "09db6ef29f8233675584da32a6814d5e36a6ac0f0aa369b893452fa616e5f3ad"
DEBS_SHA = "482143e2350231d1a6ef9e138626ba4e80641e7cc256049b1cf0afcb73388b0e"
HOST_TOOLS = {
    "msys/bin/qemu-system-x86_64.exe": "35b741d707d4b2ab7a1d8323491d2980fec3eef36addb693f7000f6edc50463c",
    "linux": "d8808aa4ca188560da1e6d749dcb930c87a5fd8b11ebff1f3fa6d728af35203d",
    "msys/share/qemu/bios-256k.bin": "ae6f6aa973aaccc143f57aa960fb035fd9de4daee4ad0cd713322f8c259e7650",
}
BUILD_TOOLS = {
    "busybox-static.deb": "3d3fdbe91d4660c873e14b092c213fe81c1da6362daa236eb25d0171eb108744",
    "initrd.gz": "cb24a28a5ba13dfb22e6e75bdd8ab997dbdee6e3ec6c1102f6c7f93044bd817d",
    "libc6.deb": "ba4f88f73dbc3ae9055f3c20f4523bfdbaf1ad13ff95e258924f77d20b4fbedf",
    "libstdc++6.deb": "5cd3171216d4ab0fc911cfe9c35509bf2dd8f47761c43b7f6a4296701551a24d",
    "libgcc-s1.deb": "3016e62cb4b7cd8038822870601f5ed131befe942774d0f745622cc77d8a88f7",
    "zlib1g.deb": "d7dd1d1411fedf27f5e27650a6eff20ef294077b568f4c8c5e51466dc7c08ce4",
}


def fingerprint(path):
    require(path.is_file() and path.resolve()==path and not path.is_symlink(), f"缺少或重定向的文件 {path}")
    digest = sha256()
    with path.open("rb") as stream:
        for buf in iter(lambda:stream.read(1<<20), b""):
            digest.update(buf)
    return digest.hexdigest()


def check_tools(pins):
    for name,key in pins.items():
        require(fingerprint(TOOLS/name)==key,"隔离环境版本不符 "+name)


def preflight():
    check_tools(HOST_TOOLS)
    require(RUNTIME.is_file(), "需要通用隔离运行时，请先执行 python -m Journey.guest_image --debs <离线依赖目录>")
    require(fingerprint(RUNTIME)==RUNTIME_SHA, "隔离运行时摘要不符")


class Cpio:
    """Deterministic newc writer. All destinations are paths inside guest RAM."""
    def __init__(self, out):
        self.out = out
        self.names = set()

    def put(self, name, data=b"", mode=0o100644, major=0, minor=0, *, size=None):
        require(not any(x in ("",".","..") for x in name.split("/")) and "\\" not in name
                and ":" not in name and "\0" not in name and len(name.encode()) < 4096,
                "无效的隔离文件名")
        if name in self.names:
            return
        if "/" in name:
            self.put(name.rsplit("/",1)[0],mode=0o40755)
        self.names.add(name)
        length = len(data) if size is None else size
        require(0<=length<2**32, "隔离文件过大")
        encoded = name.encode()+b"\0"
        fields = [len(self.names),mode,0,0,1,1700000000,length,0,0,major,minor,len(encoded),0]
        header = ("070701"+"".join(f"{n:08x}" for n in fields)).encode()+encoded
        self.out.write(header+b"\0"*(-len(header)%4))
        if size is None:
            self.out.write(data)
        else:
            remain = length
            while remain:
                block = data.read(min(remain,1<<20))
                require(block, "隔离输入被截断")
                self.out.write(block)
                remain -= len(block)
            require(not data.read(1), "隔离输入长度变化")
        self.out.write(b"\0"*(-length%4))

    def close(self):
        self.put("TRAILER!!!",mode=0)


def _archive(path):
    with path.open("rb") as stream:
        require(stream.read(8)==b"!<arch>\n","无效的 .deb 文件")
        while header:=stream.read(60):
            size = int(header[48:58])
            if header.startswith(b"data.tar"):
                return tarfile.open(fileobj=io.BytesIO(stream.read(size)))
            stream.seek(size+size%2,1)
    raise ValueError("缺少软件包文件")


def _modules(c, extra=()):
    data = gzip.decompress((TOOLS/"initrd.gz").read_bytes())
    pos = 0
    wanted = {n+".ko" for n in ("virtio","virtio_ring","virtio_pci_legacy_dev",
              "virtio_pci_modern_dev","virtio_pci","virtio_console","serio","i8042","libps2",
              "atkbd","vivaldi-fmap","input-core")}
    if extra:
        wanted = {n+".ko" for n in extra}
    while data[pos:pos+6]==b"070701":
        fields = [int(data[pos+i:pos+i+8],16) for i in range(6,110,8)]
        start = pos+110
        end = start+fields[11]
        name = data[start:end-1].decode().split("/")[-1]
        offset = (end+3)//4*4
        if name in wanted:
            c.put("mods/"+name,data[offset:offset+fields[6]])
        pos = (offset+fields[6]+3)//4*4
    if extra:
        require(all("mods/"+name in c.names for name in wanted),"隔离来宾缺少只读数据盘驱动")


def _software(c, path):
    with _archive(path) as archive:
        for item in archive:
            name = item.name.removeprefix("./")
            if not name.startswith(("lib/","lib64/","usr/lib/","usr/bin/","usr/share/X11/",
                    "usr/share/wine/","usr/share/fonts/","usr/share/fontconfig/","etc/fonts/","etc/wine/")):
                continue
            if "/dri/" in name and not name.endswith("/swrast_dri.so"):
                continue
            if item.isfile() or item.islnk():
                c.put(name,archive.extractfile(item).read(),0o100000|(item.mode&0o777))
            elif item.issym():
                c.put(name,item.linkname.encode(),0o120777)


def _runtime(out, debs):
    c = Cpio(out)
    for name in "dev tmp proc sys root run etc usr/bin usr/lib bin sbin opt mnt var/log var/lib var/cache".split():
        c.put(name,mode=0o40755)
    c.put("dev/console",b"",0o020600,5,1)
    c.put("etc/passwd",b"root:x:0:0:root:/root:/bin/sh\n")
    c.put("etc/group",b"root:x:0:\n")
    c.put("etc/hosts",b"127.0.0.1 localhost journey\n")
    with _archive(TOOLS/"busybox-static.deb") as archive:
        c.put("bin/busybox",archive.extractfile("./bin/busybox").read(),0o100755)
    c.put("bin/sh",b"busybox",0o120777)
    _modules(c)
    with _archive(debs/"libz-mingw-w64.deb") as archive:
        item = next(x for x in archive if x.isfile() and x.name.endswith("i686-w64-mingw32/lib/zlib1.dll"))
        c.put("usr/lib/i386-linux-gnu/wine/i386-windows/zlib1.dll",archive.extractfile(item).read(),0o100755)
    for path in sorted(debs.glob("*.deb"),key=lambda f:f.name):
        _software(c,path)
    for name in BUILD_TOOLS:
        if name.startswith(("lib","zlib")):
            _software(c,TOOLS/name)
    c.put("usr/bin/wine",b"/usr/lib/wine/wine",0o120777)
    c.put("usr/bin/wineserver",b"/usr/lib/wine/wineserver32",0o120777)
    c.put("usr/lib/wine/wineserver",b"wineserver32",0o120777)
    for name in ("usr/lib/wine/wine","usr/lib/wine/wineserver32","usr/bin/Xvfb","usr/bin/xdotool",
                 "usr/bin/xkbcomp","lib/ld-linux.so.2","lib64/ld-linux-x86-64.so.2","mods/virtio_console.ko"):
        require(name in c.names,"运行时缺少 "+name)
    c.close()


def build(debs):
    check_tools(BUILD_TOOLS)
    manifest = {f.stem:fingerprint(f) for f in debs.glob("*.deb")}
    require(sha256(json.dumps(manifest,sort_keys=True).encode()).hexdigest()==DEBS_SHA,
            "需要与运行时版本匹配的完整离线 Debian 依赖目录")
    require(RUNTIME.resolve()==RUNTIME, "隔离运行时路径重定向")
    RUNTIME.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(dir=RUNTIME.parent) as scratch:
        tmp = Path(scratch)/RUNTIME.name
        with tmp.open("xb") as out:
            _runtime(out,debs)
        key = fingerprint(tmp)
        print(key,tmp.stat().st_size)
        require(key==RUNTIME_SHA,"生成的运行时版本不匹配")
        if RUNTIME.exists():
            require(fingerprint(RUNTIME)==key,"已有其他运行时，拒绝覆盖")
        else:
            tmp.rename(RUNTIME)


if __name__=="__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("--debs",required=True,type=Path)
    build(cli.parse_args().debs.resolve(strict=True))
