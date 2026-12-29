"""Limit valid ranked proposals before handing them to the strict proposal verifier."""
import goals as g
import goal_worker


def ranked(snap,answer):
    # Never trim malformed options, duplicate pairs or unavailable actions out of sight.
    room=snap["limit"]
    all_steps=g.steps({**snap,"limit":sum(len(u["available"]) for u in snap["targets"].values())},answer)
    if len(all_steps)<=room:
        return answer,{}
    accepted=[]
    for group in answer["groups"]:
        if not room:
            break
        targets=group["targets"][:room]
        accepted.append({**group,"targets":targets})
        room-=len(targets)
    chosen={"groups":accepted}
    g.proposal(snap,chosen)
    return chosen,{"ranking":answer,"deferred":len(all_steps)-snap["limit"]}


def previous(state,root,attempt):
    """Recover a ranked CLI response only if the single error was exceeding the limit."""
    g.path(state,root)
    g.check(type(attempt) is int and attempt>0,"Invalid attempt")
    job=state/"pool/attempts"/root/str(attempt)
    def file(name):
        item=job/name
        g.check(item.resolve(strict=True)==item and item.stat().st_size<=1024*1024,"Invalid saved file")
        return item
    req,_,snap=goal_worker.assemble(file("context.tsv"))
    g.check(snap["id"]==root and req==g.read(file("request.json")) and
            g.read(file("failure.json"))=={"reason":"ValueError"} and
            file("artifact").read_bytes()==b"no-answer\n" and not (job/"response.json").exists() and
            file("verdict").read_text(encoding="utf8").strip().split("\t")[-1]=="plan-rejected" and
            g.read(file("work/format.json"))==req["schema"],"Unrecognized prior rejection")
    answer=g.read(file("work/final.json"))
    _,metrics=ranked(snap,answer)
    g.check(metrics.get("deferred",0)>0,"Not an over-limit ranking")
    return snap,answer,{"root":root,"attempt":attempt,"answer":g.digest(answer),"request":req["request"]}


class Bounded:
    def __init__(self,state,snap,provider):
        self.state=state
        self.snap=snap
        self.provider=provider

    def invoke(self,work,prompt,schema):
        ref=self.snap.get("replay")
        if ref:
            old,raw,stamp=previous(self.state,ref["root"],ref["attempt"])
            g.check(stamp==ref and replacement(old,stamp)==self.snap,"Ranking changed before replay")
            meta={"provider":"replay","model":"local","usage":{},"replay":ref}
        else:
            raw,meta=self.provider.invoke(work,prompt,schema)
        chosen,record=ranked(self.snap,raw)
        return chosen,{**meta,**record}


def inference(context,provider):
    _,_,snap=goal_worker.assemble(context)
    return goal_worker.inference(context,Bounded(context.parents[4],snap,provider))


def replacement(old,stamp):
    key=g.digest(["ranked-v1",old["id"],stamp])
    return {**old,"id":"gp."+old["goal"]+"."+key[:18],"replay":stamp}


def continue_plan(db,state,spec,lines,p,advance):
    """Retain rejected attempts as history. Authorize at most one strictly bounded replay.

    This handles rejections from supervisors that predate ranked admission. Normal
    dispatch, verification and budget reservation remain in the native scheduler.
    """
    if p["status"]!="PLAN_BLOCKED":
        return
    timeline=p["timeline"]
    nondone=[cycle for cycle in timeline if cycle["state"]!="ACCEPTED"]
    if len(nondone)!=1 or nondone[0]["state"]!="BLOCKED":
        return
    failed=nondone[0]
    root=failed["task"]
    done={event["task"] for event in timeline if event["state"]=="ACCEPTED"}
    recovered=any(g.load(state,tid).get("replay",{}).get("root")==root for tid in done)
    if not recovered:
        try:
            g.checked_artifact(db,state,root,failed["attempt"])
            old,_,stamp=previous(state,root,failed["attempt"])
        except (OSError,ValueError,LookupError,TypeError):
            return
    failed["retained"]=True
    if not p["offers"]:
        if recovered:
            p["status"]="BLOCKED" if not p["targets"] or p["gates"] or p["unmet"] or p["blocked"] else "COMPLETE"
        return
    meta=dict(db.execute("SELECT * FROM meta"))
    cap=min(int(meta["limit"])-int(meta["spent"])-1,p["remainingChildren"])
    if p["remainingCalls"]<=0 or cap<=0:
        p["status"]="BUDGET"
        return
    snap=g.snapshot(spec,{**p,"status":"PLANNABLE"},cap)
    if not recovered:
        if snap!=old:
            return
        snap=replacement(old,stamp)
    if any(c["task"]==snap["id"] for c in timeline):
        p["status"]="STALLED"
        return
    p["status"]="PLANNABLE"
    if advance:
        g.freeze(state,snap)
        lines.append(g.row(snap))
        p["status"]="PLANNED"
