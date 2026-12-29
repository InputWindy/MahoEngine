"""Read registered package reports as data, preserving original source line numbers."""
from collections import deque
from dataclasses import dataclass
from pathlib import Path
import re
from . import project as p

PRIVATE = re.compile(
    r"(?i)(?:(?<![\w])[a-z]:[\\/]|/users/|/home/|-----begin [\w ]*private key|"
    r"\bsk-[\w-]{18,}|bearer\s+\S{12,}|(?:api[_-]?key|password|secret|access[_-]?token)\s*[=:]\s*['\"]?\S{7,}|"
    r"data:[^,\n]{1,60};base64,)")
INDEX = "study/@catalog"
CAP = 24000


@dataclass(frozen=True)
class Report:
    path: Path
    package: str

    def lines(self):
        p.require(self.path.is_file() and self.path.resolve()==self.path,"资料路径已改变")
        with self.path.open("r",encoding="utf-8-sig",errors="replace") as stream:
            while line:=stream.readline(1024*1024):
                # Skip unbounded single lines without changing subsequent source line numbers.
                if not line.endswith("\n") and len(line)==1024*1024:
                    while line and not line.endswith("\n"):
                        line=stream.readline(1024*1024)
                    yield ""
                else:
                    yield "" if PRIVATE.search(line) or "\0" in line else line.rstrip("\n")


def reports():
    info=p.descriptor()
    root=p.STATE/"package"
    result={}
    for name in info["reports"]:
        path=root/name
        p.require(path.is_relative_to(root) and ".." not in path.parts
                  and path.relative_to(root).as_posix()==name and not PRIVATE.search(name),
                  "静态分析路径无效")
        if path.name.casefold() not in {"agents.md","skill.md"}:
            result["study/"+name]=Report(path,info["id"])
    return result


def catalog(study):
    # A null line count denotes a streaming report. Identity is the verified archive digest.
    index={k:None if isinstance(v,Report) else v.count("\n")+1 for k,v in study.items()}
    version=p.digest({k:v.package if isinstance(v,Report) else v for k,v in study.items()})
    if len(p.encode(index).encode())>20000:
        study[INDEX]="\n".join(index)
        index={INDEX:len(index)}
    return index,version


def overview():
    info=p.identity()
    examples=[]
    for name,report in list(reports().items())[:12]:
        excerpt=next((s[:220] for _,s in zip(range(20),report.lines()) if s.strip()),"")
        examples.append(dict(file=name,excerpt=excerpt))
    return dict(project=info,staticAnalysis=examples)


def window(files, query):
    name=query["file"]
    p.require(name in files,"未登记的资料 "+name)
    source=files[name]
    lines=source.lines() if isinstance(source,Report) else iter(source.split("\n"))
    first,last=query["start"] or 1,query["end"]
    p.require(first>=1 and (last==0 or first<=last),"无效行号 "+name)
    needle=query["needle"]
    before=deque(maxlen=12)
    rows=[]
    size=0
    for n,line in enumerate(lines,1):
        if n<first:
            continue
        if last and n>last:
            break
        if needle:
            pos=line.find(needle)
            if pos<0:
                before.append((n,line))
                continue
            # Ensure that even for long lines the requested hit is actually visible.
            line=line[max(0,pos-1600):] if len(line.encode())>CAP else line
            size=len(line.encode())
            while before and size+len(before[-1][1].encode())+1<=CAP:
                size+=len(before[-1][1].encode())+1
                rows.insert(0,before.pop())
            size-=len(line.encode())
            last=min(last or n+16,n+16)
            needle=""
        width=len(line.encode())+int(bool(rows))
        if rows and width+size>CAP:
            break
        rows.append((n,line.encode()[:CAP].decode("utf8","ignore")))
        size+=width
        if size>=CAP or n==last:
            break
    p.require(not needle,"未找到关键词 "+name)
    p.require(rows,"无效行号 "+name)
    return dict(file=name,line=rows[0][0],end=rows[-1][0],text="\n".join(s for _,s in rows))
