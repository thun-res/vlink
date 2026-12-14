#!/usr/bin/env python3
"""
Typical VLink Python Launcher example:
1. Deterministic DAG orchestration + WheelTimer + per-task latency stats via vlink.LauncherScheduler
2. Programmatic process supervision with Launcher.Config and LauncherNotify ready/heartbeat
3. Live Launcher.serve() + TransportConfig (domain_id / security) + ProxyConfig + LauncherClient ops
"""

import os
import signal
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

        fired = threading.Event()
        if not sched.post_delayed(20, fired.set, 100, vlink.LauncherScheduler.TimerBackend.Wheel):
            raise RuntimeError("scheduler.post_delayed() failed")
        if not fired.wait(timeout=1.0):
            raise RuntimeError("WheelTimer callback timed out")
        if not sched.wait_for_idle(1000):
            raise RuntimeError("scheduler.wait_for_idle() timed out")
        print("WheelTimer fired, task_stats:", [(s.name, s.runs, s.max_us) for s in sched.task_stats()])


def run_sensor():
    stopping = False

    def request_stop(*_):
        nonlocal stopping
        stopping = True

    signal.signal(signal.SIGTERM, request_stop)
    notify = vlink.LauncherNotify
    notify.set_status("warming-up")
    if not notify.ready():
        raise RuntimeError("Unable to report sensor readiness")

    frame = 0
    while not stopping and not notify.stop_requested():
        frame += 1
        notify.set_status(f"healthy #{frame}")
        notify.heartbeat()
        time.sleep(0.05)
    notify.stopping()


def demo_supervised_process_and_live_client():
    sensor = vlink.Launcher.ProcessSpec()
    sensor.name = "py_sensor"
    sensor.cmd = sys.executable
    sensor.args = [os.path.abspath(__file__), "--sensor"]
    sensor.notify_ready = True
    sensor.policy.watchdog_ms = 1000

    cfg = vlink.Launcher.Config()
    cfg.name = f"py-supervisor-demo-{os.getpid()}"
    cfg.stop_timeout_ms = 2000
    cfg.transport.domain_id = 186
    cfg.transport.security = False
    cfg.proxy.enabled = False
    cfg.processes = [sensor]

    launcher = vlink.Launcher()
    if not launcher.set_config(cfg):
        if "Effective 'intra://' notify channel cannot supervise cross-process unit" in launcher.last_error():
            print("[SKIP] Process supervision requires a non-intra transport")
            return
        raise RuntimeError(launcher.last_error())

    rc_box = []
    srv_thread = threading.Thread(target=lambda: rc_box.append(launcher.serve(register_state=True)))
    srv_thread.start()
    try:
        result = vlink.Launcher.wait_instance_ready(cfg.name, "", 5000, cfg.transport)
        if not result.ready:
            raise RuntimeError(result.detail)
        print("Ready:", result.detail)

        with vlink.LauncherClient(cfg.name, cfg.transport) as cli:
            snap = cli.query(2000, max_events=0, include_dag=False)
            if not snap.running or snap.pid != os.getpid():
                raise RuntimeError("Expected the local demo instance to be running")
            u = snap.units[0]
            print(f"Remote query: unit={u.name} pid={u.pid} state={u.state} status={u.status_text!r}")

            res = cli.control(vlink.Launcher.ControlOp.RestartUnit, sensor.name, 8000)
            if not res.ok:
                raise RuntimeError(res.message)
            snap2 = cli.query(2000, max_events=0, include_dag=False)
            if snap2.units[0].pid == u.pid:
                raise RuntimeError("Expected a new PID after RestartUnit")
            print(f"Hot-restarted {sensor.name}: old_pid={u.pid} -> new_pid={snap2.units[0].pid} req={res.request_id}")

        vlink.Launcher.stop_instance(cfg.name, 5000, cfg.transport)
    finally:
        launcher.request_stop()
        srv_thread.join(timeout=8.0)

    if rc_box != [0]:
        raise RuntimeError(f"serve exited with {rc_box}")


if __name__ == "__main__":
    if not hasattr(vlink, "Launcher"):
        print("[SKIP] Launcher bindings disabled in build")
        sys.exit(0)
    if sys.argv[1:] == ["--sensor"]:
        run_sensor()
        sys.exit(0)
    vlink.Logger.init("py_launcher_demo")
    demo_deterministic_scheduler()
    demo_supervised_process_and_live_client()
    print("Python Launcher demo completed successfully.")
