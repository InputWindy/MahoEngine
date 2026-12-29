"""Check proposals and evidence independently of the worker implementation."""
from pathlib import Path
import re
import sys


def verify(role, source, result):
    if role == "planner":
        rows = [row.split("\t") for row in result.splitlines()]
        if len(rows) != 2:
            return False
        focus, child = rows
        return (len(focus) == 4 and focus[:3] == ["focus", "normalize", "40"]
                and bool(focus[3].strip()) and len(child) == 6
                and child[:3] == ["create", "terms", "analyst"]
                and bool(child[3].strip()) and child[4] == source and bool(child[5].strip()))
    words = re.findall(r"[a-z]+", source.lower())
    if role == "formatter":
        return result.splitlines() == [" ".join(words)]
    if role == "analyst":
        rows = [row.split("\t") for row in result.splitlines()]
        return rows == [[word, str(words.count(word))] for word in sorted(set(words))]
    return False


if __name__ == "__main__":
    context, artifact, verdict = map(Path, sys.argv[1:])
    task = context.read_text(encoding="utf-8").splitlines()[0].split("\t")
    if verify(task[5], task[9], artifact.read_text(encoding="utf-8")):
        line = f"PASS\t独立核对通过\t{task[1]}.checked"
    else:
        line = f"REWORK\t结果与输入或任务要求不符\t{task[1]}.mismatch"
    verdict.write_text(line + "\n", encoding="utf-8", newline="\n")
