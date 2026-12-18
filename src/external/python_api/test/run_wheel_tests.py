import os
import subprocess
import sys
from pathlib import Path

if __name__ == "__main__":
    if os.environ.get("VLINK_RUN_UNIT_TESTS") == "false":
        print("[SKIP] Python wheel unit tests disabled")
    else:
        for name in ("test_vlink.py", "test_vlink_coverage.py", "test_vlink_full.py"):
            subprocess.run([sys.executable, Path(__file__).with_name(name)], check=True)
