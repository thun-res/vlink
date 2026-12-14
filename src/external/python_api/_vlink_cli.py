"""
Console script entry points for bundled VLink CLI executables.
"""

import os
from pathlib import Path
import subprocess
import sys


def _run(name: str) -> None:
    site_dir = Path(__file__).resolve().parent
    pkg_dir = site_dir / "vlink"
    exe_name = f"{name}.exe" if os.name == "nt" else name
    for candidate in (pkg_dir / "bin" / exe_name, pkg_dir / exe_name):
        if candidate.is_file():
            if os.name == "nt":
                env = os.environ.copy()
                dll_dirs = [str(pkg_dir)]
                bin_dir = pkg_dir / "bin"
                if bin_dir.is_dir():
                    dll_dirs.append(str(bin_dir))
                libs_dir = site_dir / "vlink.libs"
                if libs_dir.is_dir():
                    dll_dirs.append(str(libs_dir))
                existing = env.get("PATH", "")
                env["PATH"] = os.pathsep.join(dll_dirs + ([existing] if existing else []))
                proc = subprocess.Popen([str(candidate), *sys.argv[1:]], env=env)
                while True:
                    try:
                        raise SystemExit(proc.wait())
                    except KeyboardInterrupt:
                        pass
            os.execv(str(candidate), [str(candidate), *sys.argv[1:]])
    raise SystemExit(f"vlink: bundled executable not found: {exe_name}")


def main_info() -> None:
    _run("vlink-info")


def main_bag() -> None:
    _run("vlink-bag")


def main_eproto() -> None:
    _run("vlink-eproto")


def main_efbs() -> None:
    _run("vlink-efbs")


def main_list() -> None:
    _run("vlink-list")


def main_monitor() -> None:
    _run("vlink-monitor")


def main_parse() -> None:
    _run("vlink-parse")


def main_check() -> None:
    _run("vlink-check")


def main_bench() -> None:
    _run("vlink-bench")


def main_trigger() -> None:
    _run("vlink-trigger")


def main_proxy() -> None:
    _run("vlink-proxy")


def main_launcher() -> None:
    _run("vlink-launcher")


def main_foxglove() -> None:
    _run("vlink-foxglove")


def main_bag2mcap() -> None:
    _run("vlink-bag2mcap")
