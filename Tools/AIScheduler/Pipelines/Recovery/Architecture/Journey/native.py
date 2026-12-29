"""Independent native job identity, request protocol and verified reply."""
from hashlib import sha256
from pathlib import Path
import re
import sys
import time

# The scheduler invokes this file directly, from a private attempt directory.
if not __package__:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    __package__ = "Journey"

from . import prompt_assets
from .project import HERE, descriptor, digest, encode, read, require

sys.path.insert(0, str(HERE.parents[3]))
from Pool import store
from Pool.skills import from_context
from Pool.store import publish, line

POLICY = HERE/"native.json"
ROLE = "journey"
SKILL = "maho-game-logic-recovery"


def policy():
    """Resolve trusted local inputs and pin the same snapshot as the native CLI."""
    rows = [s.rstrip("\n") for s in store.policy(POLICY, "-")]
    roles = [s for s in rows if s.startswith("role\t")]
    skills = [s.split("\t",4) for s in rows if s.startswith("skill\t")]
    limits = {k:int(v) for kind,k,v in (s.split("\t",2) for s in rows) if kind=="cfg"}
    require(len(roles)==len(skills)==1 and skills[0][1:3]==[ROLE, SKILL], "派工策略或技能不匹配")
    return roles[0], skills[0][3], min(limits["calls"], limits["points"])


def task_id(spec):
    return "job."+digest(spec)[:24]


def declaration(spec):
    return line("task",task_id(spec),"workflow",spec["title"],900,ROLE,1,"provider","-",
                "项目工单","生成结构化回执","回执校验与项目验收分离",digest(spec),"auto").rstrip("\n")


def binding(spec):
    return dict(task=task_id(spec),request=digest(spec),project=spec["project"],skill=spec["skill"])


def context_data(path):
    row=path.read_text(encoding="utf-8-sig").partition("\n")[0]
    tid=row.split("\t")[1]
    state=path.parents[4]
    require(re.fullmatch(r"job\.[0-9a-f]{24}",tid)
            and path.parent==state/"pool/attempts"/tid/"1","派工路径错误")
    spec=read(state/"jobs"/(tid+".json"))
    require(spec["project"]==descriptor(state)["id"] and row==declaration(spec),"工单或所属项目变化")
    snapshots=from_context(path)
    require(set(snapshots)=={SKILL} and snapshots[SKILL]["sha256"]==spec["skill"],"技能快照变化")
    return spec,binding(spec),snapshots


def validate(x,schema):
    kind=schema["type"]
    require(kind in ("object","array","string","integer","boolean"),"unsupported type")
    if kind=="object":
        fields=schema["properties"]
        require(type(x) is dict and set(x)==set(fields),"fields")
        for name,f in fields.items():
            validate(x[name],f)
    elif kind=="array":
        require(type(x) is list and len(x)<=200,"array size")
        for item in x:
            validate(item,schema["items"])
    else:
        require(type(x) is {"string":str,"integer":int,"boolean":bool}[kind],"scalar type")
        if kind=="string":
            require(len(x)<=6000 and "\0" not in x,"text size")
    if "enum" in schema:
        require(x in schema["enum"],"unknown value")


def inference(context,provider):
    spec,req,skills=context_data(context)
    job=context.parent
    require(read(job/"request.json")==req,"原生派工请求不一致")
    header=prompt_assets.check_request(spec["prompt"])
    content=skills[SKILL]["content"]
    require(spec["preamble"]==header and sha256(content.encode()).hexdigest()==spec["skill"],
            "前置说明或技能快照与工单不符")
    prompt=header+"\n"+content+"\n"+spec["prompt"]
    answer,receipt=provider.invoke(job/"work",prompt,spec["schema"])
    publish(job/"response.json",encode(dict(binding=req,answer=answer,receipt=receipt))+"\n")
    return receipt


def worker(mode,context,artifact,verdict=None):
    spec,req,_=context_data(context)
    job=context.parent
    reply=job/"response.json"
    if mode=="serve":
        publish(job/"request.json",encode(req)+"\n")
        until=time.monotonic()+270
        while time.monotonic()<until and not (job/"failure.json").exists():
            if reply.exists():
                publish(artifact,encode(read(reply))+"\n")
                return
            time.sleep(.2)
        publish(artifact,"no-response\n")
        return
    require(mode=="verify","phase")
    try:
        response=read(reply)
        require(response["binding"]==req and not (job/"failure.json").exists() and
                artifact.read_bytes()==(encode(response)+"\n").encode(),"changed receipt")
        validate(response["answer"],spec["schema"])
        decision=line("PASS","模型结构回执有效，实测与审阅另计",digest(response))
    except (OSError,ValueError,TypeError,KeyError):
        decision=line("BLOCKED","无有效模型回执","invalid-response")
    publish(verdict,decision)


if __name__=="__main__":
    worker(sys.argv[1],*map(Path,sys.argv[2:]))
