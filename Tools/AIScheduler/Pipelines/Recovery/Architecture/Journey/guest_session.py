"""A QMP recording session. Only physical input, frame sampling and transport state."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing, suppress
from hashlib import sha256
import json
import queue
import re
import shutil
import sqlite3
import struct
import subprocess
import tempfile
import threading
import time
import zlib
from pathlib import Path

from . import guest_boot, guest_image, project as p
from .project import require

HELLO = b"HELLO\n"
XWD = (160,7,2,24,800,600,0,0,32,0,32,32,3200,4,0xff0000,0xff00,0xff,8,256,256)
OFFSET = XWD[0]+XWD[19]*12
FRAME = OFFSET+3200*600
FILES = ("input.rr","display.xwd","serial.txt","events.jsonl","frames.jsonl",
         "decisions.jsonl","argv.json","closed","objective.json","player-receipt.json","independent.md")


def read_frame(path, number, total):
    size = len(HELLO)+total*FRAME
    require(1<=number<=total and path.resolve(strict=True)==path and path.stat().st_size==size,
            "采样位置错误")
    with path.open("rb") as f:
        require(f.read(len(HELLO))==HELLO,"画面流头无效")
        f.seek((number-1)*FRAME,1)
        data = f.read(FRAME)
    require(len(data)==FRAME and path.stat().st_size==size,"采样发生变化")
    return data


def screenshot(raw):
    require(len(raw)==FRAME and struct.unpack_from(">20I",raw)==XWD,"来宾画面格式不匹配")
    plane = raw[OFFSET:]
    rgb = bytearray(800*600*3)
    rgb[::3],rgb[1::3],rgb[2::3] = plane[2::4],plane[1::4],plane[::4]
    def chunk(tag,data):
        return struct.pack(">I",len(data))+tag+data+struct.pack(">I",zlib.crc32(tag+data))
    rows = b"".join(b"\0"+rgb[i:i+2400] for i in range(0,len(rgb),2400))
    return (b"\x89PNG\r\n\x1a\n"+chunk(b"IHDR",struct.pack(">IIBBBBB",800,600,8,2,0,0,0))
            +chunk(b"IDAT",zlib.compress(rows))+chunk(b"IEND",b""))


def log(path,data):
    with path.open("ab") as stream:
        stream.write(p.encode(data).encode()+b"\n")


def tokens(data):
    return [x.decode("ascii") for x in re.findall(rb"(?m)^ACTION ([a-z0-9]+) [0-9.]+\r?$",data)]


class Qmp:
    def __init__(self, proc, stop, seconds):
        self.proc,self.stop = proc,stop
        self.deadline = time.monotonic()+seconds
        self.events = queue.Queue()
        def collect():
            try:
                for line in proc.stdout:
                    self.events.put(json.loads(line))
            finally:
                self.events.put(None)
        self.reader = threading.Thread(target=collect,daemon=True)
        self.reader.start()

    def guard(self):
        if self.stop.exists():
            raise InterruptedError("已请求暂停，保留未完成录制")
        require(self.proc.poll() is None,"虚拟机意外退出")
        if time.monotonic()>=self.deadline:
            raise TimeoutError("试玩时间已满")

    def receive(self):
        end = time.monotonic()+45
        while time.monotonic()<end:
            self.guard()
            try:
                event = self.events.get(timeout=.2)
            except queue.Empty:
                continue
            require(event is not None and "error" not in event,"虚拟机应答失败")
            return event
        raise TimeoutError("虚拟机应答超时")

    def call(self, name, **args):
        self.guard()
        self.proc.stdin.write((json.dumps({"execute":name,"arguments":args})+"\n").encode())
        self.proc.stdin.flush()
        while True:
            item = self.receive()
            if "return" in item:
                return item["return"]

    def count(self):
        return self.call("query-replay")["icount"]

    def until(self, condition, seconds):
        end = time.monotonic()+seconds
        while time.monotonic()<end:
            self.guard()
            if condition():
                return
            time.sleep(.18)
        raise TimeoutError("来宾未在期限内完成操作")


def _send(g, token):
    for code in [*token,"ret"]:
        events = [dict(type="key",data=dict(down=down,key=dict(type="qcode",data=code)))
                  for down in (True,False)]
        g.call("input-send-event",events=events)
        time.sleep(.04)


def play(g, out, player, batches):
    import hid_actions
    commands = []
    serial,display = out/"serial.txt",out/"display.xwd"

    def ready():
        lines = serial.read_bytes().splitlines()
        require(b"START_FAILED" not in lines,"程序未能在离线来宾中打开窗口，请核对入口和运行依赖")
        return b"CONTROL" in lines

    def execute(token):
        start = g.count()
        _send(g,token)
        commands.append(token)
        g.until(lambda:serial.read_bytes().splitlines().count(b"DONE")>=len(commands),180)
        data = serial.read_bytes()
        require(tokens(data)==commands and b"INPUT_ERROR" not in data,"来宾输入未确认")
        log(out/"events.jsonl",dict(input=token,start=start,end=g.count()))

    def sample(n,label):
        execute("s")
        g.until(lambda:display.stat().st_size>=len(HELLO)+FRAME*n,15)
        g.call("stop")
        raw = read_frame(display,n,n)
        row = dict(index=n,action=label,icount=g.count(),sha256=sha256(raw).hexdigest())
        with (out/f"frame-{n:03d}.png").open("xb") as png:
            png.write(screenshot(raw))
        log(out/"frames.jsonl",row)
        p.put(out/"status.json",dict(row,terminal=n>batches))
        return row

    class Stop:
        def exists(self):
            return g.stop.exists() or (out/"player-offline").exists()

    g.until(ready,600)
    execute("z")
    row = sample(1,"focus")
    with ThreadPoolExecutor(max_workers=1) as workers:
        future = workers.submit(player,out,Stop(),g.deadline-time.monotonic())
        try:
            while True:
                n = row["index"]
                path = out/f"input-{n:03d}.json"
                g.until(lambda:path.exists() or future.done(),max(1,g.deadline-time.monotonic()))
                if future.done():
                    future.result()
                    require(n>1 and not path.exists(),"试玩缺少已确认的输入")
                    return
                order = p.read(path)
                require(n<=batches and order["frame"]==n and order["sha256"]==row["sha256"],"无效的来宾输入")
                token = hid_actions.encode(order["actions"])
                log(out/"decisions.jsonl",order)
                require(shutil.disk_usage(out).free>2*1024**3,"录制空间不足")
                g.call("cont")
                execute(token)
                row = sample(n+1,order["goal"])
        finally:
            (out/"player-offline").touch()


def _scratch(path):
    """QEMU record/replay metadata only. This empty store has no guest device."""
    c = 65536
    raw = bytearray(4*c)
    struct.pack_into(">4sIQIIQIIQQIIQQQQII",raw,0,b"QFI\xfb",3,0,0,16,1<<20,0,1,c,2*c,1,0,0,0,0,0,4,104)
    struct.pack_into(">Q",raw,2*c,3*c)
    struct.pack_into(">4H",raw,3*c,1,1,1,1)
    with path.open("xb") as f:
        f.write(raw)


def _record(cmd,out,stop,seconds,player,batches):
    with (out/"qemu.err").open("xb") as err:
        proc = subprocess.Popen(cmd,cwd=out,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=err,
                                creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            (out/"pid").write_text(str(proc.pid),encoding="ascii")
            g = Qmp(proc,stop,seconds)
            require("QMP" in g.receive(),"缺少 QMP")
            g.call("qmp_capabilities")
            g.call("cont")
            play(g,out,player,batches)
        finally:
            try:
                if proc.poll() is None:
                    proc.stdin.write(b'{"execute":"quit"}\n')
                    proc.stdin.flush()
                    proc.wait(timeout=20)
            except (OSError,subprocess.TimeoutExpired):
                proc.kill()
                proc.wait(timeout=10)
            finally:
                with suppress(OSError):
                    proc.stdin.close()
                proc.stdout.close()
        require(proc.returncode==0 and not stop.exists(),"来宾未正常结束")


def run(out,stop,info,kind,seconds,batches,player):
    require(out.parent==p.STATE/"play" and out.resolve()==out and not out.exists(),"录制目录不属于当前项目")
    with closing(sqlite3.connect(guest_image.RUNTIME.parent/"guest.lock",timeout=0)) as lock:
        lock.execute("BEGIN IMMEDIATE")
        out.mkdir()
        with tempfile.TemporaryDirectory(dir=out) as scratch:
            boot = Path(scratch)/"boot.initrd"
            key,disk_key = guest_boot.assemble(boot,p.STATE,info,kind,stop)
            cmd = guest_boot.command_line(boot,disk=disk_key is not None)
            _scratch(out/"empty.qcow2")
            p.put(out/"argv.json",cmd)
            p.put(out/"objective.json",dict(mode="independent",batches=batches,projectId=info["id"],
                  entry=info["entry"],platform=kind,runtimeSha256=guest_image.RUNTIME_SHA,
                  bootSha256=key,diskSha256=disk_key))
            if stop.exists():
                raise InterruptedError("试玩已暂停")
            _record(cmd,out,stop,seconds,player,batches)
        (out/"closed").write_text("normal\n",encoding="ascii")
        files = FILES+("player-findings.jsonl",) if (out/"player-findings.jsonl").is_file() else FILES
        p.put(out/"receipt.json",dict(projectId=info["id"],files={k:guest_image.fingerprint(out/k) for k in files}))
