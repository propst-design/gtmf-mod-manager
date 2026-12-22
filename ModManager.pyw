"""Double-click silent launcher for Graviteam Tactics: Mius-Front Mod Manager."""
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
if str(HERE) not in sys.path:
    sys.path.insert(0, str(HERE))

from launch import main

if __name__ == "__main__":
    raise SystemExit(main())
