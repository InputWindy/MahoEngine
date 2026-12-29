"""One immutable package per process, one private project workspace per package."""
import difflib
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MAHO = HERE.parents[5]
HOME = Path(os.environ.get("JOURNEY_HOME",MAHO/"Build/AIScheduler/Journey")).resolve()
# cli.py selects the project before imports. No previous game's state is a fallback.
STATE = Path(os.environ.get("JOURNEY_STATE",HOME/"unbound")).absolute()
ENTRY = "web/index.html"
ALLOWED = {".html",".css",".js",".mjs",".json"}


def require(ok,why):
    if not ok:
        raise ValueError(why)


def read(path):
    return json.loads(path.read_bytes())


def descriptor(state=None):
    """Return only the chosen project's identity. Intake verifies its payload before use."""
    state=STATE if state is None else state
    path=state/"project.json"
    require(path.is_file() and path.resolve()==path,"未选择项目，请提供包含静态分析与可执行文件的压缩包")
    info=read(path)
    require(isinstance(info,dict) and re.fullmatch("[a-f0-9]{64}",state.name)
            and info.get("id")==state.name==info.get("sha256"),"项目目录与压缩包标识不匹配")
    return info


def identity(state=None):
    info=descriptor(state)
    return dict(id=info["id"],title=info["title"],executable=info["entry"],
                reportCount=len(info["reports"]))


def encode(x):
    return json.dumps(x,ensure_ascii=False,sort_keys=True,separators=(",",":"),allow_nan=False)


def digest(x):
    return hashlib.sha256(encode(x).encode()).hexdigest()


def put(path,data):
    path.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.NamedTemporaryFile("w",encoding="utf8",dir=path.parent,delete=False) as f:
        f.write(data if isinstance(data,str) else json.dumps(data,ensure_ascii=False,indent=2,allow_nan=False))
    try:
        os.replace(f.name,path)
    finally:
        Path(f.name).unlink(missing_ok=True)


def assets():
    return {}


def valid(name):
    x=PurePosixPath(name)
    return (name==x.as_posix() and len(x.parts)>1 and x.parts[0]=="web" and x.suffix in ALLOWED
            and all(re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]*",s) and not s.endswith(".")
                    and not re.fullmatch(r"(?i)(con|prn|aux|nul|com[0-9]|lpt[0-9])(\..*)?",s)
                    for s in x.parts))


def sources():
    # First source files belong to the lead, never to a template or an old checkout.
    return {}


def contents(root):
    return {p.relative_to(root).as_posix():p.read_text(encoding="utf-8")
            for p in sorted(root.rglob("*")) if p.is_file() and p.resolve()==p}


def stage(base, files):
    data=base.copy()
    seen={k.casefold():k for k in data}
    touched=set()
    for f in files:
        name,body=f["path"],f["content"]
        require(valid(name) and name not in touched and seen.setdefault(name.casefold(),name)==name,
                "非法或重复写入 "+name)
        require(type(body) is str and body.strip() and "\0" not in body,"提交文件为空或非文本")
        require(len(body.encode())<=1024*1024,"单文件超过 1 MiB")
        if name.endswith(".json"):
            json.loads(body)
        data[name]=body
        touched.add(name)
    require(data!=base,"没有产生代码变化")
    return data


def tree(data):
    key=digest(data)
    root=STATE/"trees"/key
    require(root.resolve()==root and all(valid(n) for n in data),"工作树位置或文件名无效")
    if not root.exists():
        root.parent.mkdir(exist_ok=True,parents=True)
        tmp=Path(tempfile.mkdtemp(dir=root.parent))
        try:
            for k,v in data.items():
                p=tmp/k
                p.parent.mkdir(exist_ok=True,parents=True)
                p.write_text(v,encoding="utf8",newline="")
            tmp.rename(root)
        finally:
            if tmp.exists():shutil.rmtree(tmp)
    require(digest(contents(root))==key,"工作树摘要不匹配")
    return root


def checkout(key):
    require(re.fullmatch("[a-f0-9]{64}",key),"工作树标识无效")
    root=STATE/"trees"/key
    files=contents(root)
    require(root.is_dir() and root.resolve()==root and digest(files)==key and all(valid(k) for k in files),
            "工作树缺失、被改动或不属于本工程")
    return root,files


def changes(before,after):
    result={}
    budget=40000
    for name,s in sorted(after.items(),key=lambda item:(item[0]!=ENTRY,item[0])):
        if before.get(name)==s:continue
        diff="\n".join(difflib.unified_diff(before.get(name,"").splitlines(),s.splitlines(),
                  n=1,lineterm=""))
        size=len(encode(diff).encode())
        require(size<=budget,"本次改动过大，无法完整送审，请缩小单次提交范围")
        result[name]=diff
        budget-=size
    return result


def observe():
    packet=read(STATE/"play/observations.json")
    require(packet.get("projectId")==STATE.name and packet["source"]=="fresh-guest"
            and digest({k:v for k,v in packet.items() if k!="digest"})==packet["digest"],
            "试玩记录与所选项目不符或摘要变化")
    return packet


def player_memory(packet):
    data=dict(packet.get("recordings",{}))
    for k,n in packet["observations"].items():
        data[k]={i:n[i] for i in ("start","end","system","observed","hypothesis","check") if i in n}
    for act in packet["actions"][:26]:
        data["a"+str(act["frame"])]={"frame":act["frame"],"intent":act["goal"]}
    return data


def study(packet,prior=()):
    # Historic observations are scoped to the selected package.
    path=STATE/"knowledge/screen-readings.json"
    past=read(path) if path.is_file() else {}
    recordings={f"{k}.{n}":dict(archive=k,screen=n,reading=v)
                for k,items in past.items() for n,v in items.items()}
    for earlier in prior:
        for k,n in earlier["observations"].items():
            recordings[earlier["session"]+"."+k]=dict(archive=earlier["session"],
                    start=n["start"],end=n["end"],reading=n["observed"])
    return dict(packet,recordings=recordings)


def check_browser():
    proc=subprocess.run(["node",str(HERE/"browser.cjs"),"--preflight"],stdin=subprocess.DEVNULL,
                        capture_output=True,timeout=20,creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
    require(proc.returncode==0,"浏览器验收依赖不完整 "+proc.stderr.decode("utf8","replace")[:180])


def check(root,cases):
    arg=encode(dict(root=str(root),assets=assets(),cases=cases))
    proc=subprocess.run(["node",str(HERE/"browser.cjs")],input=arg.encode(),capture_output=True,
                        timeout=max(90,50*len(cases)),creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))
    if not proc.stdout:
        raise RuntimeError("无头浏览器未返回结果 "+proc.stderr.decode("utf8","replace")[:300])
    r=json.loads(proc.stdout)
    require(len(r["cases"])==len(cases) and all(v["name"]==c["name"] for v,c in zip(r["cases"],cases)),
            "未完整执行验收场景")
    r["ok"]=bool(proc.returncode==0 and r["ok"] and all(c["ok"] for c in r["cases"]))
    return r
