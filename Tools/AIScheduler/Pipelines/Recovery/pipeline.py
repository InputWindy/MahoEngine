"""Compatibility entry for the package-based workflow."""
from pathlib import Path
import sys

if __name__=="__main__":
    sys.dont_write_bytecode=True
    sys.path.insert(0,str(Path(__file__).resolve().parent/"Architecture"))
    from Journey.cli import main
    if sys.argv[1:2]!=["journey"]:
        raise SystemExit("usage: pipeline.py journey [command] [source]")
    sys.exit(main([arg for arg in sys.argv[2:] if arg!="--architecture"]))
