"""Bind a single verified package to an offline, disposable guest. No host process runs it."""
from pathlib import PurePosixPath
from hashlib import sha256
import os
import shutil
import struct

from . import guest_image as image, project as p
from .project import require

# Keep the initramfs below the x86 loader limit. Large inputs get a separate read-only disk.
MAX_IMAGE = (2 << 30) - (32 << 20)
MAX_PAYLOAD = 4 << 30
DISK_MODULES = ("scsi_common","scsi_mod","crc64","crc64-rocksoft","crct10dif_common","crc-t10dif",
                "t10-pi","sd_mod","usb-common","usbcore","xhci-hcd","xhci-pci","usb-storage")
_DISK = """
for i in """+" ".join(DISK_MODULES)+"""; do
    insmod /mods/$i.ko || failed
done
for i in $(seq 1 30); do
    [ -b /dev/sda ] && break
    sleep 1
done
[ -b /dev/sda ] || failed
mkdir -p /payload
mount -t tmpfs -o size=5120m tmpfs /payload || failed
(cd / && /bin/busybox cpio -id < /dev/sda) || failed
"""
_INIT = r"""#!/bin/sh
export PATH=/bin:/usr/bin:/usr/lib/wine:/sbin
/bin/busybox --install -s /bin
mount -t devtmpfs none /dev
mount -t proc proc /proc
mount -t sysfs sys /sys
mount -t tmpfs tmpfs /tmp
mkdir -p /dev/pts /dev/shm /tmp/.X11-unix /tmp/.wine-0 /run/user/0
mount -t devpts devpts /dev/pts
mount -t tmpfs shm /dev/shm
chmod 700 /run/user/0 /tmp/.wine-0
chmod 1777 /tmp/.X11-unix /tmp
hostname journey
export HOME=/root LANG=C.UTF-8 LC_ALL=C.UTF-8 TZ=UTC TMPDIR=/tmp XDG_RUNTIME_DIR=/run/user/0
ulimit -c 0
failed() {
    echo START_FAILED
    sleep 30000
    exit 1
}
for i in virtio virtio_ring virtio_pci_legacy_dev virtio_pci_modern_dev virtio_pci virtio_console; do
    insmod /mods/$i.ko
done
[ -c /dev/vport0p1 ] && [ -c /dev/tty1 ] || failed
echo HELLO >/dev/vport0p1
export DISPLAY=:0 LIBGL_ALWAYS_SOFTWARE=1
Xvfb :0 -screen 0 800x600x24 -fbdir /tmp -nolisten tcp -ac -noreset &
for i in $(seq 1 30); do
    xdotool getdisplaygeometry >/dev/null 2>&1 && break
    sleep 1
done
xdotool getdisplaygeometry >/dev/null || failed
{
    IFS= read -r kind
    IFS= read -r folder
    IFS= read -r entry
} < /launch || failed
if [ "$kind" = wine32 ]; then
    export WINEPREFIX=/root/.wine WINEARCH=win32 WINEDEBUG=-all
    export WINEDLLOVERRIDES='mscoree,mshtml,winemenubuilder.exe='
    export WINESERVER=/usr/lib/wine/wineserver32 WINELOADER=/usr/lib/wine/wine
    mkdir -m 700 -p "$WINEPREFIX/drive_c/windows/system32"
    cp /usr/lib/i386-linux-gnu/wine/i386-windows/zlib1.dll "$WINEPREFIX/drive_c/windows/system32/"
    "$WINESERVER" -p
    "$WINELOADER" wineboot -i || failed
    cp /usr/lib/i386-linux-gnu/wine/i386-windows/zlib1.dll "$WINEPREFIX/drive_c/windows/system32/"
    set -- "$WINELOADER" "./$entry"
else
    set -- "./$entry"
fi
cd "/payload/$folder" || failed
"$@" </dev/null >/dev/null 2>&1 &
window() {
    xdotool search --onlyvisible --maxdepth 1 --name '.+' 2>/dev/null | tail -n1
}
for i in $(seq 1 120); do
    [ -n "$(window)" ] && break
    sleep 1
done
[ -n "$(window)" ] || failed
"""
_CONTROL = r"""
root_hex=$(LC_ALL=C xwininfo -root | awk '/Window id:/ {print $4; exit}')
root_id=$(printf '%d' "$root_hex")
ensure_focus() {
    local focus target
    focus=$(xdotool getwindowfocus -f 2>/dev/null) || focus=
    case "$focus" in
        ""|0|1|"$root_id")
            target=$(window)
            [ -z "$target" ] || xdotool windowfocus "$target" ;;
    esac
}
echo CONTROL
while read -r cmd; do
  echo ACTION "$cmd" "$(cut -d ' ' -f 1 /proc/uptime)"
  case "$cmd" in
    z) ensure_focus || echo INPUT_ERROR ;;
    s) cat /tmp/Xvfb_screen0 > /dev/vport0p1 || echo INPUT_ERROR ;;
    i*z) ensure_focus && play_inputs "$cmd" || echo INPUT_ERROR ;;
    *) echo INPUT_ERROR ;;
  esac
  echo DONE
done < /dev/tty1
sleep 30000
"""


def platform(entry):
    with entry.open("rb") as stream:
        head = stream.read(64)
        if head.startswith(b"MZ") and len(head)==64:
            stream.seek(int.from_bytes(head[60:64],"little"))
            pe = stream.read(26)
            require(len(pe)==26 and pe[:4]==b"PE\0\0","入口不是完整的 Windows PE 程序")
            machine = int.from_bytes(pe[4:6],"little")
            require(machine==0x14c and pe[24:26]==b"\x0b\x01",
                    "现有隔离环境只支持 32 位 x86 Windows 程序，未配置 Wine64 或其他架构")
            require(not (int.from_bytes(pe[22:24],"little")&0x2000),"不能以 DLL 作为试玩入口")
            return "wine32"
        if head.startswith(b"\x7fELF") and len(head)>=52 and head[5]==1:
            kind, machine = struct.unpack_from("<HH",head,16)
            require(kind in (2,3),"ELF 入口须为可执行程序")
            if (head[4],machine) in ((1,3),(2,62)):
                return "linux32" if head[4]==1 else "linux64"
    raise ValueError("隔离试玩需要 Windows x86 PE 或 Linux x86/x86-64 ELF 图形程序")


def package_path(name):
    path = PurePosixPath(name)
    require(path.parts and not path.is_absolute() and path.as_posix()==name and ".." not in path.parts
            and not any(c in name for c in "\\:\r\n\0"),"程序路径不在隔离包内")
    return path


def payload(root):
    require(root.resolve()==root and root.is_dir(),"隔离输入目录无效")
    for file in sorted(root.rglob("*")):
        require(file.resolve()==file and not file.is_symlink(),"隔离包重定向")
        if file.is_dir():
            size = None
        else:
            require(file.is_file() and file.stat().st_nlink==1,"隔离包含非法文件")
            size = file.stat().st_size
        name = file.relative_to(root).as_posix()
        package_path(name)
        require(len(name.encode()) < 4080 and all(len(s.encode())<=255 for s in name.split("/")),
                "包内路径超过来宾文件系统限制")
        yield name,file,size


def storage(root):
    size = 0
    for name,_,length in payload(root):
        require((length or 0)<(1<<32),"单个来宾文件须小于 4 GiB")
        size += (length or 0)+len(name.encode())+136
    require(size<=MAX_PAYLOAD,"整包展开后超过隔离环境的 4 GiB 载荷上限")
    total = image.RUNTIME.stat().st_size + (1<<20) + size
    return total, total>MAX_IMAGE


def preflight(info):
    require(os.name=="nt", "当前离线虚拟机工具链需要 Windows 宿主")
    root = p.STATE/"package"
    entry = root/package_path(info["entry"])
    require(entry.is_file() and entry.resolve()==entry,"隔离试玩入口无效")
    kind = platform(entry)
    image.preflight()
    size, disk = storage(root)
    if disk:
        image.check_tools({"initrd.gz":image.BUILD_TOOLS["initrd.gz"]})
    require(shutil.disk_usage(p.STATE).free > size+(2<<30),"隔离试玩的录制空间不足")
    return kind


def _write_payload(archive,state,info,stop):
    found = False
    for name,path,size in payload(state/"package"):
        if stop.exists():
            raise InterruptedError("已暂停镜像准备")
        dest = "payload/"+name
        if size is None:
            archive.put(dest,mode=0o40755)
        else:
            executable = name==info["entry"]
            found |= executable
            with path.open("rb") as src:
                archive.put(dest,src,0o100755 if executable else 0o100644,size=size)
    require(found,"隔离镜像中没有选定的入口")


def assemble(target, state, info, kind, stop):
    import hid_actions
    entry = package_path(info["entry"])
    # Paths are separate data records. Neither a file name nor a title becomes shell source.
    launch = f"{kind}\n{entry.parent.as_posix()}\n{entry.name}\n".encode()
    _, disk = storage(state/"package")
    init = _INIT if not disk else _INIT.replace("export DISPLAY=",_DISK+"\nexport DISPLAY=")
    script = (init+hid_actions.shell_driver()+_CONTROL).encode()
    disk_key = None
    with target.open("xb") as out, image.RUNTIME.open("rb") as base:
        digest = sha256()
        for chunk in iter(lambda:base.read(1<<20),b""):
            if stop.exists():
                raise InterruptedError("已暂停镜像准备")
            out.write(chunk)
            digest.update(chunk)
        require(digest.hexdigest()==image.RUNTIME_SHA,"运行时在组装过程中变化")
        archive = image.Cpio(out)
        archive.put("init",script,0o100755)
        archive.put("launch",launch)
        if disk:
            image._modules(archive,DISK_MODULES)
            backing = target.parent/"payload.raw"
            with backing.open("xb") as stream:
                files = image.Cpio(stream)
                _write_payload(files,state,info,stop)
                files.close()
                stream.write(b"\0"*(-stream.tell()%512))
                if stream.tell()<1024*1024:
                    stream.truncate(1024*1024)
            disk_key = image.fingerprint(backing)
        else:
            _write_payload(archive,state,info,stop)
        archive.close()
        require(out.tell()<=MAX_IMAGE,"隔离镜像超出上限")
    return image.fingerprint(target),disk_key


def command_line(boot, *, disk=False):
    exe,kernel,bios = (image.TOOLS/n for n in image.HOST_TOOLS)
    drives = []
    if disk:
        raw = str(boot.parent/"payload.raw").replace(",",",,")
        drives = ["-blockdev","driver=file,node-name=payload-file,read-only=on,filename="+raw,
                  "-blockdev","driver=raw,node-name=payload,read-only=on,file=payload-file",
                  "-blockdev","driver=blkreplay,image=payload,node-name=recorded,read-only=on",
                  "-device","qemu-xhci,id=usb","-device","usb-storage,drive=recorded,bus=usb.0"]
    return [str(exe),"-L",str(bios.parent),"-bios",str(bios),"-nodefaults","-no-user-config",
            "-display","none","-nic","none","-machine","pc","-accel","tcg,thread=single",
            "-cpu","qemu64","-m","10240" if disk else "6144","-smp","1","-no-reboot","-device","VGA",
            "-rtc","base=2026-01-01T00:00:00,clock=vm",
            "-icount","shift=2,sleep=on,rr=record,rrfile=input.rr",
            "-drive","if=none,id=store,file=empty.qcow2,format=qcow2",*drives,
            "-kernel",str(kernel),"-initrd",str(boot),"-append",
            "console=ttyS0,115200 rdinit=/init loglevel=4 panic=-1",
            "-serial","file:serial.txt","-device","virtio-serial-pci","-chardev","file,id=shots,path=display.xwd",
            "-device","virtserialport,chardev=shots,name=shots","-qmp","stdio","-S"]
