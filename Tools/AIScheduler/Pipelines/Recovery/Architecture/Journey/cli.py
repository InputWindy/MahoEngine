"""Select a content-addressed package before importing any stateful Journey modules."""
import argparse
import json
import os
from pathlib import Path
import re
import sys
import tempfile


DEFAULT_HOME = Path(__file__).resolve().parents[6]/"Build/AIScheduler/Journey"
COMMANDS = ("import","list","status","check","doctor","pause","serve","verify","plan","run","watch","resume")


def selected(projects, name):
    if not re.fullmatch(r"[0-9a-f]{8,64}",name):
        raise ValueError("项目标识须为至少 8 位摘要前缀")
    matches=[path for path in projects.glob(name+"*") if re.fullmatch(r"[0-9a-f]{64}",path.name)
             and (path/"project.json").is_file() and path.resolve()==path]
    if len(matches)!=1:
        raise ValueError("找不到项目或摘要前缀不唯一，请使用 list 查看项目")
    return matches[0]


def remember(home, state):
    with tempfile.NamedTemporaryFile("w",encoding="ascii",dir=home,delete=False) as f:
        f.write(state.name+"\n")
    try:
        os.replace(f.name,home/"selected")
    finally:
        Path(f.name).unlink(missing_ok=True)


def main(argv=None):
    args=list(sys.argv[1:] if argv is None else argv)
    if args and not args[0].startswith("-") and args[0] not in COMMANDS:
        args.insert(0,"import")
    parser=argparse.ArgumentParser(prog="journey",description="从静态分析和可执行文件的压缩包导入独立项目。只提供地址时只导入，不运行。")
    parser.add_argument("action",choices=COMMANDS,nargs="?",default="status")
    parser.add_argument("source",nargs="?",help="本地压缩包路径或地址")
    parser.add_argument("--project",help="已导入项目的唯一摘要前缀")
    parser.add_argument("--max-agent-calls",type=int,default=0)
    opts=parser.parse_args(args)
    if opts.source and opts.project:
        parser.error("压缩包地址和已有项目不能同时指定")
    if opts.action=="import" and not opts.source:
        parser.error("请提供压缩包地址")
    if opts.max_agent_calls<0 or (opts.action in ("watch","resume") and not opts.max_agent_calls):
        parser.error("持续运行请明确给出本次模型调用上限")
    home=Path(os.environ.get("JOURNEY_HOME",DEFAULT_HOME)).resolve()
    projects=home/"projects"
    try:
        if projects.resolve()!=projects:
            raise ValueError("项目根目录被重定向")
        if opts.action=="list":
            if opts.source or opts.project:
                parser.error("list 不接收项目参数")
            from .project import identity
            rows=[identity(path) for path in sorted(projects.glob("*")) if
                  re.fullmatch("[a-f0-9]{64}",path.name) and (path/"project.json").is_file()]
            print(json.dumps(rows,ensure_ascii=False))
            return 0
        if opts.source:
            from . import intake
            state=intake.prepare(opts.source,projects)
        elif opts.project:
            state=selected(projects,opts.project)
        elif (home/"selected").is_file():
            state=selected(projects,(home/"selected").read_text(encoding="ascii").strip())
        elif opts.action=="status":
            print(json.dumps({"status":"尚未导入项目","running":False},ensure_ascii=False))
            return 0
        else:
            raise ValueError("请先提供一个压缩包地址")
        if state.parent!=projects or state.resolve()!=state:
            raise ValueError("项目状态目录无效")
        os.environ["JOURNEY_STATE"]=str(state)
        from . import project as p
        p.require(p.STATE==state,"须在独立进程中切换项目")
        if opts.action=="pause":
            (state/"pause.request").touch()
            print("已请求暂停 "+state.name[:12])
            return 0
        identity=p.identity()
        if opts.source:
            remember(home,state)
        if opts.action in ("import","check"):
            if opts.action=="check":
                from . import intake, prompt_assets
                intake.verify(state)
                prompt_assets.load()
            print(p.encode(dict(project=identity,paused=(state/"pause.request").exists(),
                                state=str(state),action=opts.action)))
            return 0
        from .main import main as execute
        return execute([opts.action,"--max-agent-calls",str(opts.max_agent_calls)])
    except (OSError,ValueError,RuntimeError,KeyError) as exc:
        print("Journey · "+str(exc),file=sys.stderr)
        return 2
