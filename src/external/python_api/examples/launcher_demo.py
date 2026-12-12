#!/usr/bin/env python3
"""
Typical VLink Python Launcher example:
1. Deterministic DAG orchestration + WheelTimer + per-task latency stats via vlink.LauncherScheduler
2. Declarative TOML process supervision + VLink RPC LauncherNotify ready/heartbeat + events()
3. Live Launcher.serve() + TransportConfig (domain_id / security) + ProxyConfig + LauncherClient ops
"""

import os
import sys
import threading
import time

import vlink


def demo_deterministic_scheduler():
    cfg = vlink.LauncherScheduler.Config()
    cfg.name = "py-ad-pipeline"
    cfg.mode = vlink.LauncherScheduler.Mode.Deterministic
    cfg.queue = vlink.MessageLoopType.Priority

    trace = []
    with vlink.LauncherScheduler(cfg) as sched:
        sched.add_task("camera", lambda: trace.append("camera"), [], 300)
        sched.add_task("perception", lambda: trace.append("perception"), ["camera"], 250)
        sched.add_task("localization", lambda: trace.append("localization"), ["camera"], 150)
        sched.add_task("planner", lambda: trace.append("planner"), ["perception", "localization"], 100)

        ok, err = sched.validate_graph()
        if not ok:
            raise RuntimeError(f"validate_graph failed: {err}")
        print("Topological order:", sched.task_order())

        if not sched.start():
            raise RuntimeError("scheduler.start() failed")
        for frame in range(1, 4):
            trace.clear()
            if not sched.step():
                raise RuntimeError(f"scheduler.step() failed on frame {frame}")
            print(f"Frame #{frame}: {' -> '.join(trace)}")

        fired = []
        sched.post_delayed(20, lambda: fired.append("wheel-ok"), 100, vlink.LauncherScheduler.TimerBackend.Wheel)
        deadline = time.monotonic() + 1.0
        while not fired and time.monotonic() < deadline:
            time.sleep(0.01)
        if not sched.wait_for_idle(1000):
            raise RuntimeError("scheduler.wait_for_idle() timed out")
        print("WheelTimer callback:", fired, "task_stats:", [(s.name, s.runs, s.max_us) for s in sched.task_stats()])


def demo_supervised_process_and_live_client():
    py_exe = sys.executable.replace("\\", "/")
    child_code = (
        "import time, vlink\\n"
        "vlink.LauncherNotify.set_status('warming-up')\\n"
        "vlink.LauncherNotify.ready()\\n"
        "for i in range(1, 200):\\n"
        "    vlink.LauncherNotify.set_status(f'healthy #{i}')\\n"
        "    vlink.LauncherNotify.heartbeat()\\n"
        "    time.sleep(0.05)\\n"
    )
    inst_name = f"py-supervisor-demo-{os.getpid()}"
    manifest = (
        f'[launcher]\nname = "{inst_name}"\nstop_timeout_ms = 2000\n'
        'domain_id = 186\nsecurity = false\n\n'
        '[proxy]\nenabled = false\n\n'
        '[[process]]\nname = "py_sensor"\n'
        f'cmd = "{py_exe}"\n'
        f'args = ["-c", "{child_code}"]\n'
        'notify_ready = true\nwatchdog_ms = 1000\n'
    )

    tr = vlink.Launcher.TransportConfig()
    tr.domain_id = 186
    tr.security = False

    proxy_cfg = vlink.Launcher.ProxyConfig()
    proxy_cfg.enabled = False
    proxy_cfg.async_ = False

    launcher = vlink.Launcher()
    if not launcher.load_toml(manifest):
        raise RuntimeError(launcher.last_error())
    if not launcher.set_proxy_config(proxy_cfg):
        raise RuntimeError(launcher.last_error())

    rc_box = []
    srv_thread = threading.Thread(target=lambda: rc_box.append(launcher.serve(register_state=True)))
    srv_thread.start()
    try:
        ok, detail = vlink.Launcher.wait_instance_ready(inst_name, "", 5000, tr)
        if not ok:
            raise RuntimeError(detail)
        print("Ready:", detail)

        cli = vlink.LauncherClient(inst_name, tr)
        snap = cli.query(2000, max_events=0, include_dag=False)
        if snap is None or not snap.running or snap.pid != os.getpid():
            raise RuntimeError("Expected the local demo instance to be running")
        u = snap.units[0]
        print(f"Remote query: unit={u.name} pid={u.pid} state={u.state} status={u.status_text!r}")

        res = cli.control(vlink.Launcher.ControlOp.RestartUnit, "py_sensor", 8000)
        if not res.ok:
            raise RuntimeError(res.message)
        snap2 = cli.query(2000, max_events=0, include_dag=False)
        if snap2 is None or snap2.units[0].pid == u.pid:
            raise RuntimeError("Expected a new PID after RestartUnit")
        print(f"Hot-restarted py_sensor: old_pid={u.pid} -> new_pid={snap2.units[0].pid} req={res.request_id}")

        if not vlink.Launcher.stop_instance(inst_name, 5000, tr):
            raise RuntimeError("Launcher.stop_instance() failed")
    finally:
        launcher.request_stop()
        srv_thread.join(timeout=8.0)

    if rc_box != [0]:
        raise RuntimeError(f"serve exited with {rc_box}")


if __name__ == "__main__":
    vlink.Logger.init("py_launcher_demo")
    demo_deterministic_scheduler()
    demo_supervised_process_and_live_client()
    print("Python Launcher demo completed successfully.")
