"""Project-scoped native scheduling and Codex transport."""
from contextlib import closing
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
from threading import Lock
import time

from . import native as jobs, prompt_assets
from .project import STATE, MAHO, descriptor, digest, encode, read, require
from Pool.provider import Provider

HIDDEN = getattr(subprocess, "CREATE_NO_WINDOW", 0)
CLI = MAHO/"Build/AI-Shipping/bin/MahoAIScheduler.exe"


def scheduler():
    path=Path(os.environ.get("JOURNEY_SCHEDULER") or CLI)
    if not path.is_absolute() or not path.is_file():
        raise RuntimeError("找不到原生调度器，请构建 MahoAIScheduler 或设置 JOURNEY_SCHEDULER")
    return path


def provider():
    exe=os.environ.get("JOURNEY_CODEX") or shutil.which("codex.exe" if os.name=="nt" else "codex")
    return Provider("codex",model=os.environ.get("JOURNEY_MODEL") or None,
                    exe=Path(exe) if exe else None,timeout=230)


def preflight():
    """Check local dependencies only. Never reserve a job or launch a provider."""
    scheduler()
    provider().preflight()
    try:
        jobs.policy()
    except (OSError,ValueError) as exc:
        raise RuntimeError("无法加载本地派工策略或技能 "+str(exc)) from exc


def paused(state):
    if (state/"pause.request").exists() or (state/"pool/pause.request").exists():
        raise StopIteration("PAUSED")


def connect(state):
    path=state/"pool/pool.sqlite3"
    require(path.resolve()==path, "派工账本路径已重定向")
    return closing(sqlite3.connect(path.as_uri()+"?mode=ro",uri=True,timeout=10))


def ledger(state,role=None):
    """Use native attempts, not an estimated count from application logs."""
    folder=state/"pool"
    if not (folder/"pool.sqlite3").is_file():
        require(not (folder/"attempts").exists(), "缺少原生派工账本")
        return 0,{}
    with connect(state) as db:
        db.execute("BEGIN")
        meta=dict(db.execute("SELECT * FROM meta"))
        used,spent=db.execute("SELECT coalesce(sum(calls),0), coalesce(sum(cost),0) FROM attempts").fetchone()
        require((used,spent)==(int(meta["calls"]),int(meta["spent"])),"原生额度记录有误")
        if role is None:
            return used,{}
        require(not meta["owner"] and not db.execute("SELECT 1 FROM leases").fetchone(),"原生调度器仍在派工")
        require(list(db.execute("SELECT id FROM projects"))==[("p."+state.name,)],"派工账本属于其他项目")
        require(list(db.execute("SELECT line FROM policies WHERE line LIKE 'role%'"))==[(role,)],
                "原生角色或技能快照已变更")
        require(next(jobs.store.drift(db,folder),None) is None,"原生依赖或回执已变更")
        entries=dict(db.execute("SELECT t.id,r.state FROM tasks t JOIN runtime r USING(id) ORDER BY t.rowid"))
        return used,entries


def count(state):
    return ledger(state)[0]+sum(1 for _ in (state/"play").glob("hid-*/objective.json"))


def calls():
    return count(STATE)


def native(allowance):
    return Pool(STATE,allowance)


class Models:
    def __init__(self,pool):
        self.pool=pool

    def ask(self,spec):
        paused(STATE)
        header=prompt_assets.check_request(spec["prompt"])
        return self.pool.ask(dict(spec,preamble=header,project=self.pool.project_id,skill=self.pool.skill))


class Pool:
    """One exclusive dispatcher per package. Only the native scheduler spends calls."""
    def __init__(self,state,allowance):
        self.state=state
        self.allowance=allowance
        self._lock=None
        self._dispatch=Lock()

    def __enter__(self):
        require(self._lock is None,"派工器已经打开")
        self.project_id=descriptor(self.state)["id"]
        self.role,self.skill,self.limit=jobs.policy()
        for path in ("dispatch.sqlite3","jobs","pool","tasks.tsv","pool/dispatch.json"):
            require((self.state/path).resolve()==self.state/path, "派工路径已重定向")
        lock=sqlite3.connect(self.state/"dispatch.sqlite3",timeout=0)
        try:
            lock.execute("BEGIN IMMEDIATE")
            ledger(self.state,self.role)
            require(self.allowance is None or type(self.allowance) is int and self.allowance>=0,"无效派工额度")
            self.ceiling=self.limit if self.allowance is None else min(self.limit,self.calls()+self.allowance)
        except BaseException as exc:
            lock.close()
            if isinstance(exc,sqlite3.OperationalError):
                raise RuntimeError("无法独占当前项目的派工账本") from exc
            raise
        self._lock=lock
        return self

    def __exit__(self,*_):
        self._lock.close()
        self._lock=None

    def calls(self):
        return count(self.state)

    def _budget(self):
        return self.calls(),self.ceiling

    def ask(self,spec):
        require(self._lock is not None,"请先打开派工器")
        require(self._dispatch.acquire(blocking=False),"已有原生任务执行中")
        try:
            return self._ask(spec)
        finally:
            self._dispatch.release()

    def _ask(self,spec):
        state=self.state
        paused(state)
        require(jobs.policy()==(self.role,self.skill,self.limit),"派工策略已变更")
        require(spec["project"]==self.project_id==descriptor(state)["id"] and spec["skill"]==self.skill
                and spec["preamble"]==prompt_assets.check_request(spec["prompt"])
                and spec["schema"].get("type")=="object" and spec["title"].strip(),"无效模型请求")
        used,entries=ledger(state,self.role)
        # Each failed attempt is retained. A replay finds the next attempt by its predecessor.
        while entries.get(jobs.task_id(spec)) in ("BLOCKED","FAILED","INTERRUPTED","REWORK","STALE"):
            spec=dict(spec,retry=jobs.task_id(spec))
        tid=jobs.task_id(spec)
        if entries.get(tid)!="ACCEPTED":
            before,limit=self._budget()
            if before>=limit:
                raise StopIteration("MODEL_LIMIT")
            cli=scheduler()
            agent=provider()
            agent.preflight()
            self._sync(cli,entries,spec)
            self._run(cli,agent,tid)
            after,entries=ledger(state,self.role)
            require(after==used+1,"实际调用数量与派工不符")
            if entries.get(tid)!="ACCEPTED":
                raise RuntimeError("未取得有效回执 "+tid+" "+str(entries.get(tid)))
        require(read(state/"jobs"/(tid+".json"))==spec,"模型请求与原生工单不符")
        data=read(state/"pool/attempts"/tid/"1/artifact")
        require(data["binding"]==jobs.binding(spec),"工单回执不匹配")
        jobs.validate(data["answer"],spec["schema"])
        return data["answer"],tid

    def _sync(self,cli,entries,spec):
        state=self.state
        (state/"jobs").mkdir(exist_ok=True)
        (state/"pool").mkdir(exist_ok=True)
        tid=jobs.task_id(spec)
        path=state/"jobs"/(tid+".json")
        if not path.exists():
            jobs.publish(path,encode(spec)+"\n")
        require(read(path)==spec,"工单已变更")
        entries.setdefault(tid,"NEW")
        pid="p."+self.project_id
        lines=[jobs.line("project",pid,"项目 "+self.project_id[:12]),
               jobs.line("goal","workflow",pid,"项目工作流")]
        for key in entries:
            item=read(state/"jobs"/(key+".json"))
            require(key==jobs.task_id(item) and item["project"]==self.project_id,"工单标识或项目不匹配")
            lines.append(jobs.declaration(item)+"\n")
        jobs.publish(state/"tasks.tsv","".join(lines))
        allowed={tid:dict(role=jobs.ROLE,version=digest(spec))}
        jobs.publish(state/"pool/dispatch.json",encode(dict(schema=1,tasks=allowed))+"\n")
        proc=subprocess.run([cli,"pool","sync","--state",state,"--policy",jobs.POLICY,"--catalog",state/"tasks.tsv"],
                            stdin=subprocess.DEVNULL,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,
                            creationflags=HIDDEN,timeout=90)
        if proc.returncode:
            raise RuntimeError("原生同步失败 "+proc.stdout.decode("utf8","replace")[-1000:])

    def _run(self,cli,agent,tid):
        state=self.state
        job=state/"pool/attempts"/tid/"1"
        with connect(state) as db:
            meta=dict(db.execute("SELECT * FROM meta"))
            require(not meta["owner"] and db.execute("SELECT state,attempt FROM runtime WHERE id=?",
                    (tid,)).fetchone()==("READY",0),"当前工单不可执行")
        owner="batch-"+meta["generation"]+"-"+str(int(meta["round"])+1)
        args=[cli,"pool","run","--state",state,"--rounds","1","--jobs","1","--enable-ai","--max-agent-calls","1"]
        paused(state)
        with subprocess.Popen(args,stdin=subprocess.DEVNULL,stdout=subprocess.DEVNULL,
                              stderr=subprocess.STDOUT,creationflags=HIDDEN) as proc:
            while proc.poll() is None:
                if not (job/"request.json").is_file():
                    time.sleep(.15)
                    continue
                try:
                    with connect(state) as db:
                        db.execute("BEGIN")
                        require(dict(db.execute("SELECT * FROM meta"))["owner"]==owner and
                                db.execute("SELECT state,attempt FROM runtime WHERE id=?",
                                           (tid,)).fetchone()==("RUNNING",1),"原生派工租约不符")
                    require((job/"work").resolve(strict=True)==job/"work","工作目录有误")
                    with (job/"claim.json").open("x",encoding="utf8") as claim:
                        claim.write(encode({"task":tid}))
                    paused(state)
                    jobs.inference(job/"context.tsv",agent)
                except BaseException as exc:
                    jobs.publish(job/"failure.json",encode({"error":type(exc).__name__})+"\n")
                    raise
                break
            if proc.wait(timeout=360) not in (0,2):
                raise RuntimeError("原生派工失败 "+tid)
        paused(state)


def verify_play(packet):
    from .play import verify
    verify(packet)


def work(*args):
    from .author import work as implement
    return implement(*args)
