"""SQLite persistence for the native scheduler. No scheduling or worker dispatch here."""
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import sys
import tempfile
from datetime import datetime, timezone

SCHEMA = """
CREATE TABLE IF NOT EXISTS meta(key TEXT PRIMARY KEY, value TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS projects(id TEXT PRIMARY KEY, title TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS goals(id TEXT PRIMARY KEY, project TEXT, title TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS tasks(id TEXT PRIMARY KEY, goal TEXT, title TEXT, priority INTEGER,
    role TEXT, cost INTEGER, resources TEXT, needs TEXT, evidence TEXT, next TEXT,
    observed TEXT, version TEXT, gate TEXT);
CREATE TABLE IF NOT EXISTS runtime(id TEXT PRIMARY KEY, state TEXT, attempt INTEGER, failures INTEGER,
    repeats INTEGER, signal TEXT, reason TEXT, artifact TEXT, readyAfter INTEGER, boost INTEGER,
    sinceRound INTEGER, parent TEXT);
CREATE TABLE IF NOT EXISTS policies(seq INTEGER PRIMARY KEY, line TEXT NOT NULL);
CREATE TABLE IF NOT EXISTS events(seq INTEGER PRIMARY KEY, utc TEXT, taskId TEXT, kind TEXT, message TEXT);
CREATE TABLE IF NOT EXISTS attempts(taskId TEXT, number INTEGER, state TEXT, reason TEXT,
    observation TEXT, folder TEXT, started TEXT, ended TEXT, cost INTEGER, calls INTEGER,
    PRIMARY KEY(taskId,number));
CREATE TABLE IF NOT EXISTS artifacts(taskId TEXT, number INTEGER, filename TEXT, digest TEXT, bytes INTEGER,
    PRIMARY KEY(taskId,number,filename));
CREATE TABLE IF NOT EXISTS leases(taskId TEXT, resource TEXT, owner TEXT, PRIMARY KEY(taskId,resource));
CREATE TABLE IF NOT EXISTS decisions(taskId TEXT, number INTEGER, utc TEXT, action TEXT, reviewer TEXT, note TEXT);
CREATE INDEX IF NOT EXISTS task_events ON events(taskId,seq);
"""
TABLES = {"project":"projects", "goal":"goals", "task":"tasks", "runtime":"runtime"}
CAP = 16*1024*1024

class SnapshotChanged(RuntimeError):
    """Abort the transaction before adopting changed inputs or receipts."""

def check(ok, reason):
    if not ok:
        raise ValueError(reason)

def line(*items):
    items = list(map(str,items))
    check(not any(any(ord(c)<32 for c in value) for value in items), "Control character in field")
    return "\t".join(items)+"\n"

def publish(path, text):
    path = Path(path)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf8", newline="\n", dir=path.parent,
                                     delete=False, prefix=".publish-") as out:
        out.write(text)
    try:
        os.replace(out.name,path)
    finally:
        Path(out.name).unlink(missing_ok=True)

def fingerprint(path):
    path = Path(path)
    check(not path.is_symlink() and path.is_file(), f"Missing or linked file: {path}")
    with path.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()

def unique_object(items):
    check(len(dict(items))==len(items),"Duplicate JSON key")
    return dict(items)

def skill_snapshot(name, path):
    """Read only the entry point named in a trusted role, never task-supplied paths."""
    check(re.fullmatch(r"[a-z0-9]+(?:-[a-z0-9]+)*",name) and len(name)<=64,"Invalid skill name")
    entry=Path(path)
    check(entry.is_absolute() and entry.name=="SKILL.md" and not entry.is_symlink(),
          "Expected an absolute SKILL.md path")
    entry=entry.resolve(strict=True)
    check(entry.is_file() and entry.parent.name==name and entry.stat().st_size<=65536,
          "Invalid skill directory or oversized SKILL.md: "+name)
    data=entry.read_bytes()
    content=data.decode("utf8")
    lines=content.removeprefix("\ufeff").splitlines()
    check(len(data)<=65536 and "\0" not in content and lines and lines[0]=="---" and "---" in lines[1:],
          "Invalid SKILL.md: "+name)
    end=lines.index("---",1)
    names=[s.partition(":")[2].strip() for s in lines[1:end] if s.startswith("name:")]
    check(names in ([name],['"'+name+'"'],["'"+name+"'"]) and any(s.strip() for s in lines[end+1:]),
          "Skill name mismatch or empty instructions: "+name)
    return entry,hashlib.sha256(data).hexdigest(),content

def policy(path, bindings):
    src = Path(path).resolve(strict=True)
    values = {"here":str(src.parent), "python":sys.executable}
    if bindings != "-":
        file = Path(bindings).resolve(strict=True)
        values["vars"] = str(file)
        for row in file.read_text(encoding="utf-8-sig").splitlines():
            if not row or row.startswith("#"):
                continue
            key,sep,value=row.partition("=")
            check(sep and value and re.fullmatch("[A-Z0-9_]+",key) and key not in values,"Invalid binding "+key)
            values[key]=value
    def expand(text):
        check(isinstance(text,str) and text, "Empty command or policy value")
        def sub(m):
            k=m[1]
            if k in ("context","artifact","verdict","regression","work","dir","task","attempt","prompt"):
                return m[0]
            check(k in values,"Unbound policy value: "+k)
            return values[k]
        return re.sub(r"\{([^{}]+)\}",sub,text)
    cfg=json.loads(src.read_text(encoding="utf-8-sig"),object_pairs_hook=unique_object)
    check(set(cfg)<={"limits","resources","roles"}, "Unknown policy field")
    limits={"jobs":4,"points":200,"calls":0,"attempts":3,"noProgress":2,"backoff":2,"maxNew":16}
    check(set(cfg.get("limits",{}))<=limits.keys(), "Unknown limit")
    limits.update(cfg.get("limits",{}))
    for key,val in limits.items():
        ceiling={"jobs":16,"attempts":100,"noProgress":100,"maxNew":256,"backoff":3600}.get(key,100000000)
        check(type(val) is int and (0 if key in ("calls","maxNew","backoff") else 1)<=val<=ceiling,"Invalid "+key)
        yield line("cfg",key,val)
    for key,val in sorted(cfg.get("resources",{}).items()):
        check(type(val) is int and 1<=val<=1000000,"Invalid resource capacity")
        yield line("capacity",key,val)
    for name,r in sorted(cfg["roles"].items()):
        check(set(r)<={"kind","timeout","worker","verify","regress","git","repo","revision","inputs",
                       "canCreate","skills","jobDefaults"},
              "Unrecognized field in role "+name)
        kind=r.get("kind","job")
        timeout=r.get("timeout",60)
        check(kind in ("job","agent","planner") and type(timeout) is int and 1<=timeout<=86400,"Invalid role")
        dirs=["-"]*3
        if any(k in r for k in ("git","repo","revision")):
            dirs=[expand(r[k]) for k in ("git","repo","revision")]
            check(Path(dirs[0]).is_absolute() and Path(dirs[0]).is_file() and Path(dirs[1]).is_absolute()
                  and Path(dirs[1]).is_dir() and re.fullmatch("[0-9a-fA-F]{40}|[0-9a-fA-F]{64}",dirs[2]),"Pin a Git revision")
        allowed=r.get("canCreate",[])
        check(isinstance(allowed,list) and (not allowed or kind=="planner") and
              all(k in cfg["roles"] and cfg["roles"][k].get("kind")!="planner" for k in allowed),"Invalid canCreate")
        defaults=r.get("jobDefaults",{})
        check(type(defaults) is dict and ("jobDefaults" not in r or kind=="planner"),
              "Only planners can specify jobDefaults")
        jobs=[]
        for child,spec in sorted(defaults.items()):
            check(child in allowed and cfg["roles"][child].get("kind","job")=="job",
                  "jobDefaults requires an allowed job: "+child)
            check(type(spec) is dict and set(spec)=={"gate","resources"} and spec["gate"] in ("auto","review"),
                  "Invalid jobDefaults for "+child)
            resources=spec["resources"]
            check(type(resources) is str and resources,"Expected job resources or '-'")
            keys=resources.split(",")
            check(resources=="-" or (len(keys)==len(set(keys)) and
                  all(k and k in cfg.get("resources",{}) for k in keys)),"Invalid job resources for "+child)
            jobs.append(line("jobDefault",name,child,spec["gate"],resources))
        commands=[]
        files=set()
        for phase in ("worker","verify","regress"):
            if phase=="regress" and phase not in r: continue
            cmd=r[phase]
            check(isinstance(cmd,list) and cmd,"Expected nonempty argv list")
            args=[expand(s) for s in cmd]
            exe=Path(args[0])
            check(exe.is_absolute() and exe.is_file(),"Absolute executable required: "+args[0])
            files.add(exe.resolve())
            for arg in args[1:]:
                if "{" not in arg and len(arg)<1024 and Path(arg).is_absolute() and Path(arg).is_file():
                    files.add(Path(arg).resolve())
            commands.append(line("command",name,phase,*args))
        check(r["worker"]!=r["verify"],"Worker and verifier require distinct invocations")
        check(isinstance(r.get("inputs",[]),list),"Expected input list")
        files.update(Path(expand(f)).resolve(strict=True) for f in r.get("inputs",[]))
        if dirs[0]!="-": files.add(Path(dirs[0]).resolve())
        skills=r.get("skills",{})
        check(isinstance(skills,dict) and len(skills)<=8 and ("skills" not in r or skills),
              "Expected 1..8 named skills")
        snapshots=[]
        if skills:
            check(kind!="job" and any("{context}" in arg or "{prompt}" in arg for arg in r["worker"]),
                  "Skill roles need an agent or planner consuming context or prompt")
            for key,path in skills.items():
                entry,stamp,content=skill_snapshot(key,expand(path))
                files.add(entry)
                snapshots.append(line("skill",name,key,stamp,json.dumps(content,ensure_ascii=False)))
            check(sum(len(s.encode()) for s in snapshots)<=512*1024,"Skill context exceeds 512 KiB")
        sources={f:fingerprint(f) for f in sorted(files)}
        for snapshot in snapshots:
            _,_,key,stamp,_=snapshot.split("\t")
            check(sources[Path(expand(skills[key])).resolve(strict=True)]==stamp,"Skill changed during sync")
        rows=commands+snapshots+jobs+[line("source",name,f,sha) for f,sha in sources.items()]
        header=line("role",name,kind,timeout,*dirs,",".join(allowed) or "-").rstrip("\n")
        stamp=hashlib.sha256((header+"\n"+"".join(rows)).encode()).hexdigest()
        yield header+"\t"+stamp+"\n"
        yield from rows

def open_db(root, create=False):
    f=root/"pool.sqlite3"
    check(not f.is_symlink() and (create or f.is_file()),"Run pool sync first")
    db=sqlite3.connect(f,timeout=10,isolation_level=None)
    if create:
        db.executescript(SCHEMA)
    db.execute("PRAGMA synchronous=FULL")
    return db

def export(db, root):
    for k,v in db.execute("SELECT * FROM meta ORDER BY key"):
        yield line("meta",k,v)
    for table,sql in TABLES.items():
        for row in db.execute("SELECT * FROM "+sql+" ORDER BY id"):
            yield line(table,*row)
    for row, in db.execute("SELECT line FROM policies ORDER BY seq"):
        yield row+"\n"
    yield from drift(db,root)

def drift(db,root):
    known={}
    for row, in db.execute("SELECT line FROM policies WHERE line LIKE 'source%'"):
        _,role,path,wanted=row.split("\t")
        if path not in known:
            try:
                known[path]=fingerprint(path)
            except (OSError,ValueError):
                known[path]=None
        if known[path]!=wanted:
            yield line("changed",role)
    for tid,num,name,digest,folder in db.execute(
        "SELECT a.taskId,a.number,a.filename,a.digest,t.folder FROM artifacts a "
        "JOIN runtime r ON r.id=a.taskId AND r.attempt=a.number JOIN attempts t "
        "ON t.taskId=a.taskId AND t.number=a.number WHERE r.state IN ('ACCEPTED','REVIEW')"):
        try:
            if fingerprint(root/folder/name)==digest: continue
        except (OSError,ValueError):
            pass
        yield line("dirty",tid,name)

def store_receipts(db,root,request,receipts):
    if not receipts:
        return
    # Only adopt the bytes captured by the independent verifier. Never bless
    # a replacement simply because it happened to be on disk at commit time.
    with Path(request).with_name("receipts").open("rb") as proof:
        for tid,*lengths in receipts:
            num,folder=db.execute("SELECT number,folder FROM attempts a JOIN runtime r "
                "ON a.taskId=r.id AND a.number=r.attempt WHERE r.id=?",(tid,)).fetchone()
            for name,length in zip(("context.tsv","artifact","verdict","regression"),lengths,strict=True):
                p=root/folder/name
                size=int(length)
                if size==0 and name=="regression" and not p.exists():
                    continue
                check(0<size<=CAP,"Invalid receipt size")
                data=proof.read(size)
                check(len(data)==size,"Truncated receipt")
                digest=hashlib.sha256(data).hexdigest()
                try:
                    matches=p.stat().st_size==size and fingerprint(p)==digest
                except (OSError,ValueError):
                    matches=False
                if not matches:
                    raise SnapshotChanged(f"Changed {tid}/{name} after verification")
                db.execute("INSERT INTO artifacts VALUES (?,?,?,?,?)",(tid,num,name,digest,size))
        check(not proof.read(1),"Unexpected trailing receipt data")

def board(db):
    for k,v in db.execute("SELECT * FROM meta ORDER BY key"):
        if k!="owner": yield line("meta",k,v)
    for row in db.execute("""SELECT t.id,g.project,t.goal,t.title,r.state,t.priority,t.role,r.attempt,t.resources,
            t.needs,r.reason,t.evidence,t.next,r.artifact,t.cost,t.observed
            FROM tasks t JOIN runtime r ON t.id=r.id JOIN goals g ON t.goal=g.id
            ORDER BY t.priority+r.boost DESC,t.id"""):
        yield line("task",*(v if v!="-" else "" for v in row))
    for row in db.execute("SELECT * FROM events ORDER BY seq DESC LIMIT 100"):
        yield line("event",*row)

def remember_dispatch_guard(db, path):
    # Opt in before the first sync. Persist even if a subsequent reservation
    # fails, so deleting a broken manifest cannot silently restore open access.
    try:
        path.lstat()
    except FileNotFoundError:
        return
    db.execute("CREATE TABLE IF NOT EXISTS dispatch_guard AS SELECT CURRENT_TIMESTAMP AS enabled")

def validate_starts(db, old, meta, grouped):
    """Validate the complete pre-dispatch batch against the locked database."""
    starts=grouped.get("start",[])
    if not starts:
        return {}
    check(not old["owner"] and meta["owner"],"Invalid dispatch owner")
    previous=db.execute("SELECT coalesce(sum(calls),0) FROM attempts").fetchone()[0]
    check(int(old["calls"])==previous and old["callLimit"]==meta["callLimit"],"Inconsistent call ledger")
    roles={}
    for row, in db.execute("SELECT line FROM policies WHERE line LIKE 'role\t%'"):
        role,kind=row.split("\t")[1:3]
        roles[role]=kind
    proposed={r[0]:(r[4],r[11]) for r in grouped["task"]}
    kinds={r[0]:r[1] for r in grouped["role"]}
    seen=set()
    paid={}
    for tid,number,folder,cost,calls in starts:
        check(tid not in seen,"Duplicate dispatch "+tid)
        seen.add(tid)
        current=db.execute("SELECT role,version FROM tasks WHERE id=?",(tid,)).fetchone()
        check(current and current==proposed[tid],"Task changed before dispatch "+tid)
        role,version=current
        kind=roles[role]
        check(kind==kinds[role] and kind in ("agent","planner","job") and
              calls==("0" if kind=="job" else "1"),"Invalid role call charge "+tid)
        if calls=="1":
            paid[tid]={"role":role,"version":version}
    total=previous+len(paid)
    check(int(meta["calls"])==total and (not paid or total<=int(old["callLimit"])),
          "Invalid cumulative call charge or call limit exceeded")
    return paid

def authorize_dispatch(db, path, paid):
    if not paid or not db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='dispatch_guard'").fetchone():
        return
    check(not path.is_symlink() and path.is_file() and path.stat().st_size<=CAP,"Missing or invalid dispatch.json")
    doc=json.loads(path.read_text(encoding="utf-8-sig"),object_pairs_hook=unique_object)
    check(type(doc) is dict and set(doc)=={"schema","tasks"} and type(doc["schema"]) is int and
          doc["schema"]==1 and type(doc["tasks"]) is dict,"Invalid dispatch.json schema")
    for tid,entry in doc["tasks"].items():
        check(tid and type(entry) is dict and set(entry)=={"role","version"} and
              all(type(value) is str and value for value in entry.values()),"Invalid dispatch.json task")
    for tid,expected in paid.items():
        check(doc["tasks"].get(tid)==expected,"Dispatch not authorized for task, role and version: "+tid)
        # The new attempt has already been inserted in this transaction. The
        # count also includes interrupted, failed and superseded reservations.
        count=db.execute("SELECT count(*) FROM attempts WHERE taskId=? AND calls>0",(tid,)).fetchone()[0]
        check(count==1,"Paid dispatch already reserved for "+tid)

def upsert_snapshot(db, root, request):
    now=datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    grouped={}
    for row in Path(request).read_text(encoding="utf8").split("\n"):
        if not row: continue
        k,*fields=row.split("\t")
        grouped.setdefault(k,[]).append(fields)
    m=dict(grouped.pop("meta"))
    manifest=root/"dispatch.json"
    remember_dispatch_guard(db,manifest)
    db.execute("BEGIN IMMEDIATE")
    old=dict(db.execute("SELECT * FROM meta"))
    check(int(old.get("generation",0))==int(m["generation"]),"Lost generation race. No actions dispatched.")
    paid=validate_starts(db,old,m,grouped)
    validate=any(key in grouped for key in ("start","receipt","decision"))
    m["generation"]=str(int(m["generation"])+1)
    m["updated"]=now
    for table,sql in TABLES.items():
        rows=grouped.pop(table,[])
        db.execute("DELETE FROM "+sql)
        if rows:
            db.executemany("INSERT INTO "+sql+" VALUES ("+",".join("?"*len(rows[0]))+")",rows)
    db.execute("DELETE FROM meta")
    db.executemany("INSERT INTO meta VALUES (?,?)",m.items())
    db.execute("DELETE FROM policies")
    for key in ("cfg","capacity","role","command","skill","jobDefault","source"):
        db.executemany("INSERT INTO policies(line) VALUES (?)",[(line(key,*row).rstrip("\n"),) for row in grouped.pop(key,[])])
    db.execute("DELETE FROM leases")
    for tid,resources in db.execute("SELECT id,resources FROM tasks JOIN runtime USING(id) WHERE state IN ('RUNNING','VERIFYING')"):
        for resource in resources.split(","):
            if resource not in ("","-"):
                db.execute("INSERT INTO leases VALUES(?,?,?)",(tid,resource,m["owner"]))
    for tid,num,folder,cost,calls in grouped.pop("start",[]):
        db.execute("INSERT INTO attempts VALUES(?,?,'RUNNING','','',?,?,NULL,?,?)",(tid,num,folder,now,cost,calls))
    for tid,num,state,why,signal in grouped.pop("finish",[]):
        result=db.execute("UPDATE attempts SET state=?,reason=?,observation=?,ended=? "
                          "WHERE taskId=? AND number=? AND ended IS NULL",(state,why,signal,now,tid,num))
        check(result.rowcount==1,"Attempt already closed or not found")
    store_receipts(db,root,request,grouped.pop("receipt",[]))
    for tid,num,action,reviewer,note in grouped.pop("decision",[]):
        db.execute("INSERT INTO decisions VALUES(?,?,?,?,?,?)",(tid,num,now,action,reviewer,note))
    for tid,kind,message in grouped.pop("event",[]):
        db.execute("INSERT INTO events(utc,taskId,kind,message) VALUES(?,?,?,?)",(now,tid,kind,message))
    check(not grouped,"Unknown data rows: "+str(grouped.keys()))
    if validate:
        changed=next(drift(db,root),None)
        if changed:
            raise SnapshotChanged("Inputs changed before commit: "+changed)
    authorize_dispatch(db,manifest,paid)
    db.commit()
    # SQLite remains authoritative if publishing the read-only projection is interrupted.
    try:
        db.execute("BEGIN IMMEDIATE")
        publish(root/"board.tsv","".join(board(db)))
        db.commit()
    except (OSError,sqlite3.Error,ValueError) as exc:
        # A reader may still hold the old board open on Windows.
        try:
            publish(Path(request).with_name("out"),f"WARNING: committed, run pool publish to refresh board ({exc})\n")
        except OSError:
            pass

def main():
    cmd,directory,output,*args=sys.argv[1:]
    root=Path(directory)
    if cmd=="policy":
        publish(output,"".join(policy(args[0],args[1])))
        return
    db=open_db(root,cmd=="init")
    try:
        if cmd=="commit":
            upsert_snapshot(db,root,args[0])
            return
        db.execute("BEGIN IMMEDIATE" if cmd=="publish" else "BEGIN")
        if cmd in ("init","load"):
            publish(output,"".join(export(db,root)))
        elif cmd=="publish":
            publish(root/"board.tsv","".join(board(db)))
        elif cmd in ("status","history"):
            db.row_factory=sqlite3.Row
            if cmd=="status":
                result={"meta":dict(db.execute("SELECT * FROM meta")),
                        "counts":dict(db.execute("SELECT state,COUNT(*) FROM runtime GROUP BY state")),
                        "leases":[dict(r) for r in db.execute("SELECT * FROM leases")]}
            else:
                name=args[0]
                check(db.execute("SELECT id FROM tasks WHERE id=?",(name,)).fetchone(),"Unknown task")
                result={table:[dict(r) for r in db.execute(f"SELECT * FROM {table} WHERE taskId=?",(name,))]
                        for table in ("events","attempts","artifacts","decisions")}
            publish(output,json.dumps(result,ensure_ascii=False,sort_keys=True)+"\n")
        else:
            raise ValueError("Unknown store command")
        db.commit()
    finally:
        db.close()

if __name__=="__main__":
    try:
        main()
    except SnapshotChanged as exc:
        publish(sys.argv[3],f"Pool store: {exc}\n")
        sys.exit(3)
    except (ValueError,RuntimeError,OSError,sqlite3.Error,KeyError,TypeError) as exc:
        publish(sys.argv[3],f"Pool store: {exc}\n")
        sys.exit(1)
