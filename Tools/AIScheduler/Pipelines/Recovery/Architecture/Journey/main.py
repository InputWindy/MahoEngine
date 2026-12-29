"""Single supervisor. A persistent atomic pointer is the only Web publication operation."""
import argparse
import os
import sqlite3
import subprocess
import sys
import threading
import time
from . import project as p, runtime, controller as c, serve, prompt_assets, intake

STOP=p.STATE/"pause.request"
LIVE=p.STATE/"service.json"


def calls():
    return runtime.calls()


def validate_state():
    intake.verify(p.STATE)
    if c.FILE.exists():
        state=p.read(c.FILE)
        p.require(state.get("projectId")==p.STATE.name and state.get("entry")==p.ENTRY
                  and state.get("base")==p.digest(p.sources()) and state.get("architecture"),
                  "工单与所选压缩包或工程入口不匹配")


def pulse(message="",running=True):
    p.put(LIVE,dict(projectId=p.STATE.name,pid=os.getpid(),running=running,
                    utc=int(time.time()),calls=calls(),message=message))


def start_play():
    folder=p.STATE/"play"
    folder.mkdir(exist_ok=True)
    cmd=[sys.executable,"-B","-X","utf8","-m","Journey.play","run","--batches","60","--seconds","1800"]
    with (folder/"guest.log").open("ab") as out:
        return subprocess.Popen(cmd,cwd=p.HERE.parent,env=dict(os.environ,JOURNEY_STATE=str(p.STATE)),
              stdin=subprocess.DEVNULL,stdout=out,stderr=out,
              creationflags=getattr(subprocess,"CREATE_NO_WINDOW",0))


def archived():
    path=p.STATE/"play/observations.json"
    if path.exists():
        return p.observe()
    return {}


def handle(allowance,mode):
    packet=archived()
    state=p.read(c.FILE) if c.FILE.exists() else None
    if state:
        p.require(state.get("projectId")==p.STATE.name and state.get("entry")==p.ENTRY
                  and state.get("base")==p.digest(p.sources()) and state.get("architecture"),
                  "当前记录不属于新 Web 工程，禁止沿用历史工单")
    if not state and (not packet.get("observations") or packet["status"]=="running"):
        return "WAIT"
    with runtime.native(allowance) as pool:
        models=runtime.Models(pool)
        if state is None:
            state=c.plan(models,packet)
        if mode=="plan":
            return "PLANNED"
        if packet.get("status") in ("partial","complete") and packet.get("observations") and packet["session"] not in state["sessions"]:
            c.add_play(models,state,packet)
        if c.step(models,state):return "MORE"
        if all(t["status"]=="INTEGRATED" for t in state["tickets"]):
            c.save(state,"当前范围已接入，等待下一段观察")
            return "DONE"
        c.save(state,"没有可派工单，等待新观察")
        return "WAIT"


def verify():
    validate_state()
    p.require(c.FILE.exists(),"当前项目尚未生成工单")
    state=p.read(c.FILE)
    source=c.study_for(state,{})
    runtime.verify_play({k:v for k,v in source.items() if k!="recordings"})
    root,files=p.checkout(state["head"])
    p.require(state["checks"],"暂无已接入验收场景")
    reports=c.run_cases(root,state["checks"])
    p.require(all(r["ok"] for r in reports),"回归失败 "+str([r for r in reports if not r["ok"]])[:600])
    return dict(head=root.name,cases=len(reports),assertions=sum(x["assertions"] for x in reports),
                integrated=[t["id"] for t in state["tickets"] if t["status"]=="INTEGRATED"])


def preflight():
    from . import play
    runtime.preflight()
    p.check_browser()
    play.preflight()


def supervise(opts):
    db=sqlite3.connect(p.STATE/"supervisor-lock.sqlite3",timeout=0)
    server=None
    active=False
    try:
        try:
            db.execute("BEGIN IMMEDIATE")
        except sqlite3.OperationalError as exc:
            raise RuntimeError("当前项目的调度器已在运行或无法获取项目锁") from exc
        active=True
        # Validate before clearing a pause. Status and pause remain available on failure.
        prompt_assets.load()
        if opts.action!="resume" and STOP.exists():return 2
        validate_state()
        continuous=opts.action in ("watch","resume")
        if continuous:
            preflight()
            server=serve.server()
            threading.Thread(target=server.serve_forever,daemon=True).start()
        if opts.action=="resume":
            STOP.unlink(missing_ok=True)
            (p.STATE/"play/pause.request").unlink(missing_ok=True)
        if STOP.exists():return 2
        used=calls()
        end=used+opts.max_agent_calls
        failed=0
        guest=None
        last_play=float("-inf")
        pulse("正在核对工程和工单")
        while not STOP.exists():
            pulse()
            # A running player owns one call. Let it seal its records before checking
            # remaining budget or reserving the next job.
            if guest is not None:
                if guest.poll() is None:
                    time.sleep(3)
                    continue
                if guest.returncode and not STOP.exists():
                    raise RuntimeError("试玩进程中断，请查看当前项目 play/guest.log")
                guest=None
            try:
                if calls()>=end and continuous:
                    raise StopIteration("本次模型预算已用完")
                result=handle(max(0,end-calls()),opts.action)
                failed=0
            except (RuntimeError,sqlite3.OperationalError,OSError,subprocess.TimeoutExpired) as exc:
                failed+=1
                if not continuous or failed>3: raise
                pulse("保留断点，准备重试 · "+str(exc)[:160])
                time.sleep(10*failed)
                continue
            if result=="MORE":
                continue
            if not continuous:
                print(result)
                return 0 if result!="WAIT" else 2
            if not STOP.exists() and time.monotonic()-last_play>=75:
                with runtime.native(max(0,end-calls())) as pool:
                    if pool._budget()[1]<=pool.calls():raise StopIteration("原生额度已用完")
                guest=start_play()
                last_play=time.monotonic()
            time.sleep(6)
        return 2
    except StopIteration as exc:
        STOP.touch()
        pulse(str(exc),False)
        return 2
    except Exception as exc:
        if active:
            STOP.touch()
            pulse("调度中断 · "+str(exc)[:200],False)
        raise
    finally:
        if active and STOP.exists() and (not LIVE.exists() or p.read(LIVE).get("running")):
            pulse("已暂停",False)
        if server:
            server.shutdown()
            server.server_close()
        db.close()


def main(argv):
    parser=argparse.ArgumentParser()
    parser.add_argument("action",choices=["status","doctor","watch","plan","run","pause","resume","verify","serve"])
    parser.add_argument("--max-agent-calls",type=int,default=0)
    opts=parser.parse_args(argv)
    p.descriptor()
    if opts.action=="doctor":
        prompt_assets.load()
        validate_state()
        preflight()
        print(p.encode(dict(project=p.identity(),paused=STOP.exists(),preflight="ok")))
        return 0
    if opts.action=="status":
        d=serve.status()
        print(p.encode({k:d.get(k) for k in ("project","paused","player","status","calls","head","service")}))
        for t in d["tickets"]:
            print(t["status"],t["id"],t["title"])
        return 0
    if opts.action=="verify":
        print(p.encode(verify()))
        return 0
    if opts.action=="pause":
        STOP.touch()
        return 0
    if opts.action=="serve":
        serve.server().serve_forever()
        return 0
    if opts.max_agent_calls<0 or (opts.action in ("watch","resume") and not opts.max_agent_calls):
        parser.error("持续运行请明确给出本次模型调用上限")
    return supervise(opts)
