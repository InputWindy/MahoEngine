"""The game-neutral package and workflow entry point."""
from pathlib import Path
import sys

if __name__=="__main__":
    sys.dont_write_bytecode=True
    sys.path.insert(0,str(Path(__file__).resolve().parent/"Pipelines/Recovery/Architecture"))
    from Journey.cli import main
    sys.exit(main())
