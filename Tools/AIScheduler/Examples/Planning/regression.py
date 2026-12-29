"""Check every sample line, allowing platform line endings and an optional final newline."""
from pathlib import Path
import sys


EXPECTED = {
    "normalize": b"blue red blue red\n",
    "plan.terms": b"blue\t2\nred\t2\n",
}

if __name__ == "__main__":
    task, artifact, output = sys.argv[1:]
    if Path(artifact).read_bytes().splitlines() == EXPECTED[task].splitlines():
        line = "PASS\t与固定样例一致\tbaseline.v1"
    else:
        line = "REWORK\t固定样例有差异\tbaseline.changed"
    Path(output).write_text(line + "\n", encoding="utf-8", newline="\n")
