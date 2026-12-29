"""Two actual CLI planning cycles against a synthetic document inventory."""
from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time

HERE=Path(__file__).resolve()
POOL=HERE.parents[1]/"Pool"
sys.path.insert(0,str(POOL))
import goals
import goal_worker
from store import publish, check

class Offline:
    def invoke(self,work,prompt,schema):
        decision="verify" if "index ready" in prompt else "index"
        return {"groups":[{"action":decision,"targets":["atlas"],"reason":"measure remaining work"}]},{
            "provider":"fixture","model":"offline"}

def probe(key,op,stamp):
    return {"summary":"index ready" if op=="index" else "verified","passed":True,"signals":["index_done"]}

def test(tool,state):
    process={"stdin":subprocess.DEVNULL,"creationflags":getattr(subprocess,"CREATE_NO_WINDOW",0)}
    def call(action,*args):
        return [tool,"pool",action,"--state",state,*args]
    def command(script,*args):
        return ["{python}","-B",str(script),*args]
    config={"limits":{"jobs":2,"calls":2,"points":12,"maxNew":2,"attempts":1},"resources":{"provider":1,"local":2},
        "roles":{"goalplan":{"kind":"planner","canCreate":["goalcheck"],"timeout":15,
            "jobDefaults":{"goalcheck":{"gate":"auto","resources":"local"}},
            "worker":command(POOL/"goal_worker.py","serve","{context}","{artifact}"),
            "verify":command(POOL/"goal_worker.py","verify","{context}","{artifact}","{verdict}")},
            "goalcheck":{"kind":"job","worker":command(HERE,"worker","{context}","{artifact}"),
                         "verify":command(HERE,"verify","{context}","{artifact}","{verdict}")}}}
    spec={"project":"test","id":"docs","title":"Document audit","objective":"Verify all indexes",
          "criteria":"Each volume has a verified index","revision":1,"batch":8,
          "actions":{"index":{"title":"Index","criterion":"Pages recorded"},
                     "verify":{"title":"Verify","criterion":"Entries matched","after":{"index":"index_done"}}}}
    units={"atlas":{"title":"Atlas","version":"v1","priority":50,"scope":"Entire index","actions":["index","verify"]}}
    publish(state/"policy.json",goals.encode(config))
    pool=state/"pool"
    pool.mkdir()
    with closing(sqlite3.connect(pool/"pool.sqlite3")) as db:
        db.executescript(goals.store.SCHEMA)
        db.executemany("INSERT INTO meta VALUES (?,?)",[("version","1"),("generation","0"),("spent","0"),
          ("calls","0"),("limit","12"),("callLimit","2"),("mode","IDLE"),("owner",""),("generated","0"),
          ("round","0"),("reason","")])
        db.commit()
        for i in range(2):
            lines,progress=goals.catalog(db,state,spec,units,2,advance=True)
            if i==0:
                db.execute("DELETE FROM meta")
                db.commit()
            check(progress["status"]=="PLANNED",str(progress))
            parent=lines[-1].split("\t")
            publish(pool/"dispatch.json",goals.encode({"schema":1,"tasks":{parent[1]:{"role":"goalplan","version":parent[12]}}}))
            publish(state/"tasks.tsv","project\ttest\tExample\n"+"\n".join(lines)+"\n")
            subprocess.run(call("sync","--catalog",state/"tasks.tsv","--policy",state/"policy.json"),check=True,**process)
            job=pool/"attempts"/parent[1]/"1"
            with subprocess.Popen(call("run","--enable-ai","--max-agent-calls","1","--rounds","3"),**process) as proc:
                deadline=time.monotonic()+12
                while not (job/"request.json").exists() and proc.poll() is None and time.monotonic()<deadline:
                    time.sleep(.05)
                goal_worker.inference(job/"context.tsv",Offline())
                check(proc.wait(timeout=20)==0,"Real pool failed")
        lines,progress=goals.catalog(db,state,spec,units,2,advance=True)
        check(progress["status"]=="COMPLETE" and len(lines)==3 and len(progress["timeline"])==2,str(progress))
        check(db.execute("SELECT sum(calls),count(*) FROM attempts").fetchone()==(2,4),"Duplicate attempt")

if __name__=="__main__":
    if sys.argv[1] in ("worker","verify"):
        args=list(map(Path,sys.argv[2:]))
        goal_worker.local(sys.argv[1],args[0],args[1],args[2] if len(args)>2 else None,probe)
    else:
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as d:
            test(Path(sys.argv[1]).resolve(),Path(d).resolve())
