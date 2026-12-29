"""Local deterministic stand-ins for a planner, a job and an analyst."""
from collections import Counter
from pathlib import Path
import sys


def produce(role, text):
    if role == "planner":
        return (
            "focus\tnormalize\t40\t统一格式便于对照\n"
            f"create\tterms\tanalyst\t统计颜色词频\t{text}\t按字母顺序列出每个词和次数\n"
        )
    words = text.casefold().split()
    if role == "formatter":
        return " ".join(words) + "\n"
    if role == "analyst":
        counts = Counter(words)
        return "".join(f"{word}\t{counts[word]}\n" for word in sorted(counts))
    raise ValueError("Unexpected role")


if __name__ == "__main__":
    context, artifact = map(Path, sys.argv[1:])
    task = context.read_text(encoding="utf-8").splitlines()[0].split("\t")
    artifact.write_text(produce(task[5], task[9]), encoding="utf-8", newline="\n")
