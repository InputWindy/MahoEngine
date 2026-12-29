"""The only persisted state machine for the journey. Completed model calls are replayable."""
from datetime import datetime
from . import project as p, lead, runtime, evidence

FILE = p.STATE/"journey.json"
def save(state,label):
    state["updated"]=datetime.now().astimezone().isoformat(timespec="seconds")
    state["status"]=label
    p.put(FILE,state)


def plan(models,packet):
    runtime.verify_play(packet)
    prior=[]
    for path in sorted((p.STATE/"play").glob("hid-*/observations.json")):
        if path.parent.name==packet["session"]:continue
        other=p.read(path)
        if other.get("status")!="complete" or other.get("session")!=path.parent.name:continue
        runtime.verify_play(other)
        prior.append(other)
    source=p.study(packet,prior)
    base=p.sources()
    root=p.tree(base)
    revision=p.digest(source)
    p.put(p.STATE/"studies"/(revision+".json"),source)
    issue=None
    materials=evidence.overview()
    for _ in range(3):
        result,tid=models.ask(lead.planning(source,base,issue,materials))
        try:
            lead.validate_project(result,p.player_memory(source))
        except ValueError as exc:
            issue=dict(plan=result,reason=str(exc))
        else:
            break
    else:
        raise ValueError(issue["reason"])
    state=dict(projectId=p.STATE.name,study=revision,lead=tid,summary=result["summary"],route=result["route"],entry=p.ENTRY,
               architecture=result["architecture"],
               tickets=[lead.create_order(t) for t in result["tickets"]],head=root.name,base=root.name,
               checks=[],histories=[],sessions=[s["session"] for s in prior+[packet]],calls=models.pool.calls())
    save(state,"主 Agent 已设计新工程与依赖图")
    return state


def context(state,source,t):
    obs=p.player_memory(source)
    return dict(entry=state["entry"],route=state["route"],project=state["summary"],
                architecture=state["architecture"],bootstrap=state["head"]==state["base"],
                observations={k:obs[k] for k in t["evidence"]},
                supplemental=p.player_memory(p.read(p.STATE/"studies"/(t["supplement"]+".json"))) if t.get("supplement") else {},
                upstream=[dict(id=x["id"],summary=x.get("summary",""),files=x["writes"])
                          for x in state["tickets"] if x["id"] in t["depends"]])


def submit(models,state,t,site,source,job):
    prev=None
    if t["history"] and t["history"][-1]["before"]==state["head"]:
        before=job.parent/str(t["attempts"]-1)/"delivery.json"
        if before.exists():
            prev=p.read(before)
    answer=runtime.work(models.ask,lead.ticket(t),context(state,source,t),site,t.get("feedback",""),prev)
    p.put(job/"delivery.json",answer)
    return answer

def study_for(state,t):
    key=t.get("study",state["study"])
    p.require(isinstance(key,str) and len(key)==64 and all(ch in "0123456789abcdef" for ch in key),
              "试玩资料标识不合法")
    source=p.read(p.STATE/"studies"/(key+".json"))
    p.require(p.digest(source)==key,"试玩材料发生变化")
    p.require(source.get("projectId")==state.get("projectId")==p.STATE.name,"试玩与工单分属不同项目")
    return source


def add_play(models,state,packet):
    if packet["session"] in state["sessions"] or not packet["observations"]:
        return False
    runtime.verify_play(packet)
    source=p.study(packet)
    key=p.digest(source)
    p.put(p.STATE/"studies"/(key+".json"),source)
    result,tid=models.ask(lead.extend(state,source,"新增试玩记录已归档",evidence.overview()))
    existing=[t["id"] for t in state["tickets"]]
    if result["tickets"]:
        try:
            lead.validate(result,p.player_memory(source),existing)
        except ValueError as exc:
            state["histories"].append(dict(session=packet["session"],lead=tid,error=str(exc)))
            state["sessions"].append(packet["session"])
            save(state,"增量依赖图未通过一致性检查")
            return False
    for t in result["tickets"]:
        state["tickets"].append(dict(lead.create_order(t),study=key))
    for t in state["tickets"]:
        if t["id"] in result["retry"] and t["status"]=="BLOCKED":
            t.update(status="REWORK",feedback=result["summary"],supplement=key)
    state["sessions"].append(packet["session"])
    state["histories"].append(dict(session=packet["session"],lead=tid,summary=result["summary"]))
    save(state,"已核对新增观察")
    return True


def run_cases(root,suite):
    results=[]
    for start in range(0,len(suite),8):
        results.extend(p.check(root,suite[start:start+8])["cases"])
    return results


def evaluate(root,old,proposed,regressions):
    lead.validate_cases(proposed)
    if old is None:
        p.require(not regressions and len(proposed)>=2,"首版须有正向和对照两条独立场景")
    current=run_cases(root,proposed)
    prior=run_cases(old,proposed) if old is not None else []
    checks=run_cases(root,regressions) if all(x["ok"] for x in current) else []
    changed=any(not x["ok"] for x in prior) if prior else None
    ok=(old is None or changed) and len(checks)==len(regressions) and all(x["ok"] for x in current+checks)
    return dict(ok=ok,cases=proposed,actual=current,distinguishesPrevious=changed,
                previous=[{k:x[k] for k in ("name","ok","error")} for x in prior],
                regressions=len(checks),failedRegressions=[x for x in checks if not x["ok"]][:3])


def assess(models,state,t,source,job,delivery):
    memory=context(state,source,t)
    baseline,before=p.checkout(state["head"])
    test=dict(ok=False,reason=delivery["action"])
    diff={}
    root=None
    if delivery["action"]=="SUBMIT":
        try:
            staged=p.stage(before,delivery["files"])
            p.require(p.ENTRY in staged,"首版未提交启动入口 "+p.ENTRY)
            diff=p.changes(before,staged)
            root=p.tree(staged)
        except ValueError as exc:
            test=dict(ok=False,reason=str(exc))
    correction=None
    driver=p.digest((p.HERE/"browser.cjs").read_text(encoding="utf8"))
    t["driver"]=driver
    audit=job/"rechecks"/driver if t.get("recheck") else job
    for round_id in range(3):
        checkfile=audit/f"checks-{round_id}.json"
        if root:
            if round_id==0 and t.get("recheck"):
                previous=p.read(job/"checks-2.json")
                suite,sid=dict(cases=previous["test"]["cases"]),previous["lead"]
            else:
                ui=dict(entry=before.get(p.ENTRY,"")[:5600],recent=state["checks"][-2:])
                suite,sid=models.ask(lead.cases(lead.ticket(t),memory,diff,correction,ui))
            key=p.digest([state["head"],root.name,state["checks"],suite,sid,
                          (p.HERE/"browser.cjs").read_text(encoding="utf8")])
            if checkfile.exists() and p.read(checkfile)["key"]==key:
                test=p.read(checkfile)["test"]
            else:
                try:
                    test=evaluate(root,baseline if before else None,suite["cases"],state["checks"])
                except ValueError as exc:
                    test=dict(ok=False,reason=str(exc))
                p.put(checkfile,dict(key=key,lead=sid,test=test))
        verdict,reviewer=models.ask(lead.decide(lead.ticket(t),memory,delivery,diff,test,t["history"]))
        p.put(audit/f"review-{round_id}.json",dict(lead=reviewer,answer=verdict))
        if verdict["decision"]!="TEST" or not root:break
        correction=dict(tests=suite,reason=verdict["reason"],error=test.get("reason",""),
                        failed=[x for x in test.get("actual",[]) if not x["ok"]][:2])
    return root,test,verdict,reviewer


def finish(state,t,source,delivery,root,checks,decision,reviewer):
    t.pop("recheck",None)
    action=decision["decision"]
    reason=decision["reason"]
    if action=="INTEGRATE" and not (root and checks["ok"] and reason.strip() and delivery["action"]=="SUBMIT"):
        action="REWORK"
        reason="验收未通过，禁止发布。"+reason
    t.update(reason=reason,reviewer=reviewer,limits=decision["limits"],summary=delivery["summary"],
             checks=sum(x["ok"] for x in checks.get("actual",[])))
    t["history"].append(dict(attempt=t["attempts"],before=state["head"],decision=action,
                             reviewer=reviewer,worker=t["worker"],reason=reason))
    if action=="INTEGRATE":
        t.update(status="INTEGRATED",revision=root.name,writes=[f["path"] for f in delivery["files"]])
        state["head"]=root.name
        state["checks"].extend(checks["cases"])
    elif action=="NEEDS" and decision["orders"] and t["attempts"]<5:
        try:
            t["feedback"]=reason
            graph=lead.repair_graph(state["tickets"],t,decision["orders"],p.player_memory(source))
            for new in graph:
                if new["id"] in {o["id"] for o in decision["orders"]}:
                    new["study"]=t.get("study",state["study"])
            state["tickets"]=graph
        except ValueError as exc:
            t.update(status="BLOCKED",reason=str(exc))
    elif action=="REWORK" and t["attempts"]<4:
        t.update(status="REWORK",feedback=reason)
    else:
        t.update(status="BLOCKED")
    save(state,"主 Agent 已裁决 · "+t["title"])


def step(models,state):
    driver=p.digest((p.HERE/"browser.cjs").read_text(encoding="utf8"))
    for pending in state["tickets"]:
        if (pending["status"]=="BLOCKED" and pending["history"] and
                pending["history"][-1]["decision"]=="TEST" and pending.get("driver")!=driver and
                pending["history"][-1]["before"]==state["head"]):
            old=p.STATE/"work"/pending["id"]/str(pending["attempts"])/"checks-2.json"
            if old.exists() and p.read(old)["test"].get("cases"):
                pending.update(status="CHECKING",recheck=True,reason="验收器已更新，使用原提交和原场景复验")
    t=lead.ready(state["tickets"])
    if not t:return False
    source=study_for(state,t)
    if t["status"] not in ("WORKING","CHECKING"):
        t.update(attempts=t["attempts"]+1,status="WORKING",reason="独立施工",base=state["head"])
    job=p.STATE/"work"/t["id"]/str(t["attempts"])
    if t.get("base")!=state["head"] and not (job/"delivery.json").exists():
        t["base"]=state["head"]
    p.require(t.get("base",state["head"])==state["head"],"施工期间基线已改变")
    save(state,("主 Agent 创建新 Web 工程 · " if state["head"]==state["base"] else "施工 · ")+t["title"])
    build=job/"delivery.json"
    if build.is_file():
        delivery=p.read(build)
        p.require(not t.get("submission") or t["submission"]==p.digest(delivery),"已提交版本发生变化")
    else:
        t.pop("submission",None)
        delivery=submit(models,state,t,p.checkout(state["head"])[0],source,job)
    t.update(status="CHECKING",submission=p.digest(delivery),worker=delivery["tasks"][-1],
             reason="主 Agent 从入口回归测试",writes=[f["path"] for f in delivery["files"]])
    state["calls"]=models.pool.calls()
    save(state,"验收 · "+t["title"])
    root,result,verdict,reviewer=assess(models,state,t,source,job,delivery)
    state["calls"]=models.pool.calls()
    finish(state,t,source,delivery,root,result,verdict,reviewer)
    return True
