"""Lead decisions are typed data. The planner does not enumerate game systems."""
from .project import require,encode,ENTRY,player_memory
from . import prompt_assets
import re

S={"type":"string"}
def obj(**keys):
    return {"type":"object","properties":keys,"required":list(keys),"additionalProperties":False}
def many(item=S):
    return {"type":"array","items":item}
def choice(*values):
    return {"type":"string","enum":list(values)}
def spec(title, phase, data, schema):
    return dict(title=title,prompt=prompt_assets.load()[phase]+"\n"+encode(data),schema=schema)

ORDER=obj(id=S,title=S,goal=S,acceptance=S,evidence=many(),depends=many(),path=S)
PLAN=obj(summary=S,architecture=S,route=many(),tickets=many(ORDER))
def planning(packet,site,correction=None,materials=None):
    require(not site,"新工程必须从空目录开始")
    info=dict(observations=player_memory(packet),session=packet["session"],frames=packet["frames"],
              entry=ENTRY,files=[],correction=correction,materials=materials)
    return spec("主 Agent · 规划与派单",
       "planning", info, PLAN)


def validate_project(plan,evidence):
    validate(plan,evidence)
    require(plan["architecture"].strip(),"缺少新工程的架构说明")
    require(all(t["path"]==ENTRY for t in plan["tickets"]),"工单须从指定入口开始 "+ENTRY)
    require(all(t["depends"] for t in plan["tickets"][1:]),"后续模块必须以首版工程为前置")


def validate(plan,evidence,initial=()):
    seen=set(initial)
    require(plan["tickets"],"工单为空")
    for t in plan["tickets"]:
        key=t["id"]
        require(re.fullmatch("[a-z][a-z0-9_-]{0,60}",key) and key not in seen,"工单标识重复或错误 "+key)
        require(t["evidence"] and (evidence is None or set(t["evidence"])<=set(evidence)),"观测来源缺失 "+key)
        require(set(t["depends"])<=seen and len(set(t["depends"]))==len(t["depends"]),"前置单不存在或构成环 "+key)
        require(all(t[n].strip() for n in ("title","goal","acceptance","path")),"工单描述缺失")
        seen.add(key)


def ready(tickets):
    done={t["id"] for t in tickets if t["status"]=="INTEGRATED"}
    return next((t for t in tickets if t["status"] in ("READY","WAITING","REWORK","WORKING","CHECKING")
                 and set(t["depends"])<=done),None)


def ticket(t):
    return {k:t[k] for k in ORDER["properties"]}


def create_order(t):
    return dict(t,status="WAITING" if t["depends"] else "READY",attempts=0,checks=0,
                reason="",worker="",reviewer="",writes=[],history=[])


def repair_graph(tickets,target,extra,evidence):
    """Insert verified prerequisites before the dependent, still as a DAG."""
    index=tickets.index(target)
    prefix=tickets[:index]
    validate(dict(tickets=extra),evidence,[t["id"] for t in prefix])
    added=[create_order(t) for t in extra]
    revised=dict(target,depends=list(dict.fromkeys(target["depends"]+[t["id"] for t in added])),status="WAITING")
    new=prefix+added+[revised]+tickets[index+1:]
    # Earlier orders were already validated against their own sealed observations.
    validate(dict(tickets=new),None)
    return new

ACTIONS=("click","clickAt","clickScaled","drag","select","fill","key","hover","down","up")
ASSERTIONS=("visible","hidden","text","exact","value","url","attr","style","enabled","disabled","session","storage")
OPS=ACTIONS+("wait",)+ASSERTIONS
CASE=obj(name=S,path=S,steps=many(obj(op=choice(*OPS),selector=S,value=S)))
CODECHECK=obj(decision=choice("INTEGRATE","REWORK","TEST","NEEDS","BLOCK"),reason=S,limits=S,
              orders=many(ORDER))


def cases(order,context,diff,fix=None,ui=None):
    # The test driver defines the interaction format, independent of the target project.
    driver=dict(actions=list(ACTIONS), assertions=list(ASSERTIONS), selector="CSS",
                selectorMatches=1, unused="", waitUnit="ms", maxWait=60000,
                valueFormats=dict(clickAt="x,y", clickScaled="x,y,sourceWidth,sourceHeight",
                                  drag="x1,y1,x2,y2", key="keyName", select="optionValue",
                                  attr="name=value", style="property=value", exact="text",
                                  text="substring", up=""))
    return spec("主 Agent · 独立验收 "+order["id"],
      "cases",
      dict(task=order,context=context,driver=driver,ui=ui or {},changes=diff,correction=fix),obj(cases=many(CASE)))


def validate_cases(suite):
    require(0<len(suite)<=6 and len({s["name"] for s in suite})==len(suite),"验收必须包含不同的场景")
    for c in suite:
        require(c["path"]==ENTRY and c["name"].strip(),"只允许从启动页开始")
        ops=[e["op"] for e in c["steps"]]
        require(any(op in ACTIONS and any(tail in ASSERTIONS for tail in ops[i+1:]) for i,op in enumerate(ops)),
                "每个场景都要在操作后断言结果")


def decide(order,memory,answer,diff,test,history):
    return spec("主 Agent · 裁决 "+order["id"],
       "decide",
       dict(task=order,context=memory,submission={k:v for k,v in answer.items() if k!="files"},
            changes=diff,checks=test,history=history[-3:]),CODECHECK)


def extend(state,packet,reason,materials=None):
    return spec("主 Agent · 依据新增观察整理依赖",
       "extend",
       dict(route=state["route"],architecture=state["architecture"],entry=ENTRY,jobs=[{k:t[k] for k in ("id","title","status","reason","depends")} for t in state["tickets"]],
            reason=reason,observations=player_memory(packet),materials=materials),
       obj(summary=S,tickets=many(ORDER),retry=many()))
