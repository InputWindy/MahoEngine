"""One observation turn in an offline, headless guest. Run in a dedicated process."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
import re
import sqlite3
import sys
import threading
import time

HERE = Path(__file__).resolve()
sys.path.insert(0, str(HERE.parents[1]))
import hid_provider
import hid_mcp
import hid_console
import hid_actions
from Journey import guest_boot, guest_image, guest_session as vm, intake, project as p, prompt_assets
from Journey.project import require as need

BASE = p.STATE/"play"
STOP = BASE/"pause.request"


class Stop:
    def exists(self):
        return STOP.exists() or (BASE.parent/"pause.request").exists()


def command(provider, work, session):
    return hid_provider._command(provider,work,session,server=HERE,state=p.STATE)


def preflight():
    """Read-only environment check. The supervisor verifies the package before this call."""
    need(BASE.resolve()==BASE and BASE==p.STATE/"play","redirected guest path")
    return guest_boot.preflight(p.descriptor())


def rows(file):
    need(file.resolve()==file,"redirected evidence file")
    if not file.is_file():
        return []
    return [json.loads(line) for line in file.read_bytes().splitlines(keepends=True) if line.endswith(b"\n")]


def digest(data):
    return sha256(json.dumps(data,ensure_ascii=False,sort_keys=True,separators=(",",":")).encode()).hexdigest()


def snapshot(folder, status):
    frames = rows(folder/"frames.jsonl")
    actions = []
    for turn in rows(folder/"decisions.jsonl"):
        index = turn["frame"]
        if index>=len(frames):
            continue
        need(1<=index and turn["sha256"]==frames[index-1]["sha256"] and index==len(actions)+1,
             "unbound action")
        actions.append({k:turn[k] for k in ("frame","goal","actions","sha256")})
    notes = {}
    for note in rows(folder/"player-findings.jsonl"):
        if note["end"]>len(frames):
            continue
        need(1<=note["start"]<note["end"]<=note["frame"]<=len(frames),"invalid finding interval")
        for key in ("start","end"):
            frame = frames[note[key]-1]
            need(frame["index"]==note[key] and frame["sha256"]==note[key+"Sha256"],"unbound finding")
        notes["o"+str(len(notes)+1)] = note
    packet = dict(session=folder.name,source="fresh-guest",status=status,frames=len(frames),
                  observations=notes,actions=actions)
    if re.fullmatch("[0-9a-f]{64}",BASE.parent.name):
        packet["projectId"] = BASE.parent.name
    packet["digest"] = digest(packet)
    return packet


def publish(folder, status):
    packet = snapshot(folder,status)
    for path in (folder/"observations.json",BASE/"observations.json"):
        if path.parent.exists():
            p.put(path,packet)
    return packet


def verify(packet):
    """Read the immutable observed prefix even while the next samples are written."""
    payload = dict(packet)
    need(payload.pop("digest")==digest(payload), "changed observation packet")
    name=payload["session"]
    need(re.fullmatch(r"hid-[0-9]{5,12}-[0-9]{13}",name), "invalid session name")
    folder=BASE/name
    need(folder.resolve(strict=True)==folder, "redirected session")
    bound = re.fullmatch("[0-9a-f]{64}",BASE.parent.name)
    if bound:
        identity = p.descriptor(BASE.parent)
        objective = p.read(folder/"objective.json")
        need(packet.get("projectId")==identity["id"]==objective.get("projectId") and
             objective.get("entry")==identity["entry"],"观察不属于选定项目")
    else:
        # Historical packets are read-only. They cannot be imported into a bound project.
        need("projectId" not in packet,"请选择对应项目")
    count=packet["frames"]
    need(type(count) is int and count>1 and len(packet["actions"])==count-1,
         "empty or incomplete observation prefix")
    actual=snapshot(folder,packet["status"])
    need(actual["frames"]>=count and actual["actions"][:count-1]==packet["actions"] and
         all(actual["observations"].get(k)==v for k,v in packet["observations"].items()),
         "changed game evidence")
    events=rows(folder/"events.jsonl")
    tokens=["z","s"]
    for action in packet["actions"]:
        tokens.extend([hid_actions.encode(action["actions"]),"s"])
    need([e["input"] for e in events[:len(tokens)]]==tokens,"guest input mismatch")
    frames=rows(folder/"frames.jsonl")
    if bound:
        need(vm.tokens((folder/"serial.txt").read_bytes())[:len(tokens)]==tokens,"来宾串口动作不一致")
    need((folder/"display.xwd").resolve()==folder/"display.xwd","redirected guest display")
    with (folder/"display.xwd").open("rb") as stream:
        need(stream.read(len(vm.HELLO))==vm.HELLO,"missing guest header")
        for i in range(count):
            raw=stream.read(vm.FRAME)
            need(len(raw)==vm.FRAME and frames[i]["index"]==i+1 and
                 sha256(raw).hexdigest()==frames[i]["sha256"],"changed guest display")
    if packet["status"]=="complete":
        receipt=json.loads((folder/"receipt.json").read_bytes())
        files = vm.FILES
        if bound:
            need(receipt.get("projectId")==packet["projectId"],"来宾回执与项目不符")
            if packet["observations"]:
                files += ("player-findings.jsonl",)
        for file in files:
            need(receipt["files"][file]==guest_image.fingerprint(folder/file),"changed sealed game file")
    return dict(session=name,frames=count,notes=len(packet["observations"]),inputs=count-1)


def watch(folder, done):
    while not done.wait(2):
        if (folder/"frames.jsonl").is_file():
            try:
                publish(folder,"running")
            except OSError:
                continue


def exchange(name, order, **kwargs):
    """Stop at the requested input budget, leaving notebook operations available."""
    need(re.fullmatch(r"hid-[0-9]{5,12}-[0-9]{13}",name),"invalid guest session")
    need((BASE/name).resolve(strict=True)==BASE/name,"redirected guest session")
    objective=json.loads((BASE/name/"objective.json").read_bytes())
    if re.fullmatch("[0-9a-f]{64}",BASE.parent.name):
        need(objective.get("projectId")==BASE.parent.name,"guest session belongs to another project")
    limit=objective["batches"]
    if order and "actions" in order and order["frame"]>limit:
        return dict(frame=order["frame"],status="ended")
    return hid_console.exchange(name,order,base=BASE,read_frame=vm.read_frame,**kwargs)


def run(seconds,batches):
    need(120<=seconds<=21600 and 2<=batches<=200,"invalid session bounds")
    need(not Stop().exists(),"paused")
    name = f"hid-{time.time_ns()%10**9:09d}-{time.time_ns()//1_000_000}"
    folder = BASE/name
    info = intake.verify(p.STATE)
    kind = preflight()
    from Journey.runtime import provider
    agent = provider()
    agent.preflight()
    prompt = prompt_assets.player(batches)
    def player(folder,stop,remaining):
        return hid_provider.run_session(agent,folder,stop,seconds=remaining,base=BASE,
                                        command=command,prompt=prompt)
    done=threading.Event()
    observer=threading.Thread(target=watch,args=(folder,done),daemon=True)
    publish(folder,"running")
    observer.start()
    status="failed"
    try:
        vm.run(folder,Stop(),info,kind,seconds,batches,player)
        status="complete"
    except (InterruptedError,TimeoutError):
        status="partial"
    finally:
        done.set()
        observer.join()
        result=publish(folder,status)
    return result


def main():
    if len(sys.argv)==2 and sys.argv[1].startswith("hid-"):
        p.descriptor()
        need(BASE.resolve()==BASE, "redirected guest path")
        hid_mcp.serve(sys.argv[1],BASE,exchange,hid_actions.HELP,sys.stdin.buffer,sys.stdout.buffer)
        return 0
    cli=argparse.ArgumentParser()
    cli.add_argument("action",choices=["run","resume","pause","status","verify"])
    cli.add_argument("--seconds",type=int,default=660)
    cli.add_argument("--batches",type=int,default=8)
    opt=cli.parse_args()
    need(BASE.resolve()==BASE,"redirected guest path")
    if opt.action=="pause":
        p.descriptor()
        BASE.mkdir(parents=True,exist_ok=True)
        STOP.touch()
        return 0
    if opt.action=="status":
        print((BASE/"observations.json").read_text("utf8") if (BASE/"observations.json").exists() else "{}")
        return 0
    if opt.action=="verify":
        print(json.dumps(verify(json.loads((BASE/"observations.json").read_bytes()))))
        return 0
    p.descriptor()
    BASE.mkdir(parents=True,exist_ok=True)
    db=sqlite3.connect(BASE/"session.sqlite3",timeout=0)
    try:
        db.execute("BEGIN IMMEDIATE")
        prompt_assets.load()
        if opt.action=="resume":
            intake.verify(p.STATE)
            preflight()
            STOP.unlink(missing_ok=True)
        result=run(opt.seconds,opt.batches)
        print(json.dumps({k:result[k] for k in ("session","status","frames","digest")}))
        return 0 if result["observations"] else 2
    finally:
        db.close()


if __name__=="__main__":
    sys.exit(main())
