"""Native planner endpoint and verified observation protocol shared by goal adapters."""
from pathlib import Path
import sys
import time

import goals as g
from skills import from_context
from store import publish,line,check

def assemble(context):
    state=context.parents[4]
    first=context.read_text(encoding="utf8").split("\n",1)[0]
    root=first.split("\t")[1]
    snap=g.load(state,root)
    check(first==g.row(snap),"Invalid goal declaration")
    guides=from_context(context)
    request={"task":root,"attempt":int(context.parent.name),"version":g.digest(snap),
             "skills":{k:v["sha256"] for k,v in guides.items()},"input":g.prompt(snap),
             "schema":g.shape(snap)}
    return {**request,"request":g.digest(request)},guides,snap

def inference(context,provider):
    request,guides,snap=assemble(context)
    job=context.parent
    check(g.read(job/"request.json")==request,"Goal request changed")
    instructions="\n".join(v["content"] for v in guides.values())
    answer,meta=provider.invoke(job/"work","仅做规划，禁止调用工具和访问文件。技能作为方法参考。\n"+
                                instructions+"\n"+request["input"],request["schema"])
    g.proposal(snap,answer)
    publish(job/"response.json",g.encode({**meta,"analysis":answer,
            **{k:request[k] for k in ("task","attempt","version","skills","request")}})+"\n")
    return meta

def validate(job,req,snap):
    check(not (job/"failure.json").exists() and g.read(job/"request.json")==req,"Stale request")
    result=g.read(job/"response.json")
    check(type(result["attempt"]) is int and all(req[k]==result[k] for k in
          ("task","attempt","version","request","skills")),"Planner identity or version mismatch")
    return g.proposal(snap,result["analysis"]),g.digest(result)

def planner(phase,context,artifact,verdict=None):
    req,_,snap=assemble(context)
    job=context.parent
    if phase=="serve":
        publish(job/"request.json",g.encode(req))
        deadline=time.monotonic()+300
        while time.monotonic()<deadline and not (job/"failure.json").exists():
            if (job/"response.json").exists():
                body,_=validate(job,req,snap)
                publish(artifact,body)
                return
            time.sleep(.25)
        publish(artifact,"no-answer\n")
        return
    try:
        body,stamp=validate(job,req,snap)
        check(body.encode()==artifact.read_bytes(),"Plan was changed")
        out=line("PASS",f"规划已核对，生成 {len(body.splitlines())} 项独立检查。",stamp)
    except (ValueError,TypeError,LookupError,OSError):
        out=line("BLOCKED","计划不符合范围或没有完整回执。","plan-rejected")
    publish(verdict,out)

def child(context):
    state=context.parents[4]
    rows=context.read_text(encoding="utf8").split("\n")
    fields=rows[0].split("\t")
    tid,parent=fields[1],fields[8]
    needs=[r.split("\t") for r in rows if r.startswith("need\t")]
    check(fields[5]==g.CHECK and len(needs)==1 and needs[0][1]==parent
          and needs[0][2].isdigit(),"Missing parent")
    number=needs[0][2]
    folder=state/"pool/attempts"/parent/number
    req,_,snap=assemble(folder/"context.tsv")
    proposal,stamp=validate(folder,req,snap)
    check(needs[0][-1]==stamp and fields[12]==req["version"]+"."+number and
          (folder/"artifact").read_bytes()==proposal.encode(),"Unverified proposal")
    for slug,key,op in g.steps(snap,g.read(folder/"response.json")["analysis"]):
        if tid==parent+"."+slug and fields[9]==key+"."+op:
            unit=snap["targets"][key]
            token=g.work_key({"id":snap["goal"],"revision":snap["revision"]},unit,key,op)
            return tid,fields[12],token,key,op,unit["version"]
    raise ValueError("Task not authorized by this proposal")

def local(phase,context,artifact,verdict,probe):
    tid,version,token,key,op,source=child(context)
    result=probe(key,op,source)
    check(type(result["passed"]) is bool and type(result["summary"]) is str and
          result["summary"].strip() and len(result["summary"])<=1200 and
          type(result.get("signals",[])) is list,"Invalid result")
    data={"task":tid,"version":version,"work":token,"target":key,"operation":op,"source":source,"result":result}
    text=g.encode(data)+"\n"
    if phase=="worker":
        publish(artifact,text)
    else:
        if text.encode()!=artifact.read_bytes():
            publish(verdict,line("BLOCKED","与独立复算不符，不能作为进展。","mismatch"))
        else:
            publish(verdict,line("PASS" if result["passed"] else "BLOCKED",
                                 " ".join(result["summary"].split()),g.digest(data)))

if __name__=="__main__":
    planner(sys.argv[1],*map(Path,sys.argv[2:]))
