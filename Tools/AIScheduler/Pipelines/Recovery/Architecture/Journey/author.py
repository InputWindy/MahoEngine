"""Bounded, resumable Web authoring via native field requests. No candidate execution."""
from hashlib import sha256
import json
from pathlib import Path
import re

from .lead import obj, many as array, choice, S as TEXT
from .native import validate
from .project import ENTRY, ALLOWED, valid, encode, require as need
from .evidence import PRIVATE, INDEX, reports, catalog, window
from .serve import WEB_CSP
from . import prompt_assets

# The Codex provider prepends the evidence skill and caps the full request at 128 KiB.
PROMPT_LIMIT = 100_000
INT = {"type": "integer"}
RESPONSE = obj(
    action=choice("READ", "SUBMIT", "NEEDS", "BLOCK"),
    queries=array(obj(file=TEXT, start=INT, end=INT, needle=TEXT)),
    edits=array(obj(path=TEXT, op=choice("CREATE", "APPEND", "REPLACE"), find=TEXT, text=TEXT)),
    needs=array(obj(title=TEXT, goal=TEXT, reason=TEXT)),
    citations=array(obj(file=TEXT, line=INT, claim=TEXT)), summary=TEXT, limits=TEXT)
GUIDE = prompt_assets.load()["worker"]
BOOTSTRAP = prompt_assets.load()["bootstrap"]

def task(title, instruction, data, schema):
    return dict(title=title,prompt=instruction+"\n"+encode(data),schema=schema)


def allowed(name):
    parts = name.split("/")
    return (valid(name)
            and not any(re.match(r"(?i)^(tests?|fixtures?|evidence|results|credentials?|secrets?|private)(?:$|[.-])",p)
                        for p in parts))


def project(site):
    files = {}
    site = Path(site).resolve(strict=True)
    base = site/"web"
    if not base.is_dir() or base.resolve()!=base:
        return files
    for p in sorted(base.rglob("*")):
        name = p.relative_to(site).as_posix()
        if not (allowed(name) and p.is_file() and p.resolve()==p and p.stat().st_size<=1024*1024):
            continue
        try:
            text = p.read_text(encoding="utf-8-sig")
        except UnicodeDecodeError:
            continue
        if "\x00" not in text and not PRIVATE.search(text):
            files[name] = text
    return files


def edit(site, files, edits):
    """Build a private in-memory overlay. Invalid edits roll back the whole response."""
    changed = {}
    for item in edits:
        name, op = item["path"],item["op"]
        need(allowed(name), "只可修改 web/ 下的网页文本")
        find, fragment = item["find"],item["text"].replace("\r\n","\n")
        need(not PRIVATE.search(fragment), "请勿提供外部路径、凭证或嵌入媒体")
        before = changed.get(name,files.get(name))
        if op=="CREATE":
            target = site/name
            need(before is None and not target.exists() and target.resolve()==target
                 and not any(k.casefold()==name.casefold() for k in [*files,*changed]),
                 "创建路径冲突 "+name)
            need(not find, "CREATE 不需要 find")
            content = fragment
        else:
            need(before is not None, "未登记的工程文件 "+name)
            if op=="APPEND":
                need(not find, "APPEND 不需要 find")
                content = before+fragment
            else:
                find = find.replace("\r\n","\n")
                count = before.count(find)
                need(op=="REPLACE" and find and count==1, f"{name} 精确匹配 {count} 处，请读取后重试")
                content = before.replace(find,fragment,1)
        need(len(content.encode("utf8"))<=1024*1024, "文件超出静态预览大小上限")
        changed[name]=content
    return changed


def work(ask, ticket, context, site, feedback, previous=None):
    """One ticket, with each read/edit round individually charged and resumable by ask."""
    site = Path(site).resolve(strict=True)
    original = project(site)
    study = reports()
    index,version = catalog(study)
    files = original.copy()
    previous = previous or {}
    tasks, seen, windows = [],set(),[]
    for out in previous.get("files",[]):
        name = out["path"]
        need(allowed(name) and not PRIVATE.search(out["content"]), "返工文件无效")
        need(name in original or ((site/name).resolve()==site/name and not (site/name).exists()),"返工路径冲突")
        files[name] = out["content"]
    bootstrap = context.get("bootstrap") is True
    guide = BOOTSTRAP if bootstrap else GUIDE
    workspace = dict(entry=ENTRY, writableRoot=Path(ENTRY).parent.as_posix(),
                     extensions=sorted(ALLOWED), textOnly=True, contentSecurityPolicy=WEB_CSP,
                     maxStringLength=6000, maxFileBytes=1024*1024)
    title = ("主 Agent 开工 · " if bootstrap else "施工 Agent · ") + ticket["id"]
    def query(file,end=0):
        return dict(file=file,start=1,end=end,needle="")
    awaiting = [query(k) for k in [ticket["path"],*[out["path"] for out in previous.get("files",[])]]
                if k in files]
    note = previous.get("summary","")
    issue = ""
    for turn in range(1,9):
        staged = [name for name in files if allowed(name) and files[name]!=original.get(name)]
        data = dict(ticket=ticket, context=context, workspace=workspace, feedback=feedback, progress=note, error=issue,
                    turn=turn, remaining=8-turn, staged=staged, windows=[],
                    catalog={**index,**{k:v.count("\n")+1 for k,v in files.items()}},
                    version=sha256(encode([version,files]).encode()).hexdigest())
        budget = PROMPT_LIMIT-len(encode(data).encode())-len(guide.encode())-256
        need(budget>3000, "施工上下文过长")
        requested = []
        for q in awaiting:
            try:
                requested.append(window(study if q["file"].startswith("study/") else files,q))
            except ValueError as exc:
                data["error"]=str(exc)[:240]
        for block in [*requested,*windows]:
            if block in data["windows"]:
                continue
            size = len(encode(block).encode())+2
            if size>budget:
                continue
            data["windows"].append(block)
            budget-=size
            seen.update((block["file"],n) for n,line in enumerate(block["text"].split("\n"),block["line"])
                        if line.strip())
        windows=data["windows"]
        spec=task(title,guide,data,RESPONSE)
        response, tid=ask(spec)
        tasks.append(tid)
        validate(response,RESPONSE)
        note=response["summary"][:2200]
        action=response["action"]
        needs=response["needs"]
        if action in ("BLOCK","NEEDS") and (action=="BLOCK" or (needs and all(
                all(x.strip() for x in n.values()) for n in needs))):
            return dict(action=action,files=[],summary=note,needs=needs,citations=[],
                        limits=response["limits"],tasks=tasks)
        issue=""
        awaiting=response["queries"]
        try:
            need(action in ("SUBMIT","READ"),"NEEDS 必须提供完整前置单")
            changed = edit(site,files,response["edits"])
            if action=="SUBMIT":
                need(changed.get(ENTRY,files.get(ENTRY,"")).strip(), "请创建正常入口 "+ENTRY)
                output=[dict(path=k,content=v) for k,v in {**files,**changed}.items()
                        if allowed(k) and original.get(k)!=v]
                need(output and all(x["content"].strip() for x in output),"未提供有效的源码变更")
                for out in output:
                    if out["path"].endswith(".json"):
                        json.loads(out["content"])
                for ref in response["citations"]:
                    name,n=ref["file"],ref["line"]
                    need(name.startswith("study/") and (name,n) in seen
                         and name in study and name!=INDEX and ref["claim"].strip(),
                         "请引用已读取的 study/ 报告原始非空行 "+name+" "+str(n))
                return dict(action=action,files=output,summary=note,needs=needs,
                            citations=response["citations"],limits=response["limits"],tasks=tasks)
            need(changed or awaiting, "READ 需要查询文件或暂存改动")
            files.update(changed)
            windows=[w for w in windows if w["file"] not in changed]
            awaiting.extend(query(k) for k in changed)
        except ValueError as exc:
            issue = "本轮编辑全部未应用。"+str(exc)[:350]
    return dict(action="BLOCK",files=[],summary="本轮资料与编辑往返已用完",needs=[],
                citations=[],limits=issue or note,tasks=tasks)
