#!/usr/bin/env python3
"""Measure Launcher RPCs and lifecycle operations against a real local server."""

import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
import uuid
from concurrent.futures import ThreadPoolExecutor
from threading import Barrier

import vlink


def summary(samples):
    samples = sorted(samples)
    result = {"n": len(samples), "mean_us": sum(samples) / len(samples) / 1000, "max_us": samples[-1] / 1000}
    for p in (50, 95, 99):
        result[f"p{p}_us"] = samples[(len(samples) * p + 99) // 100 - 1] / 1000
    return result


def query_series(client, pid, count, full, args, barrier):
    barrier.wait(timeout=15)
    start = time.perf_counter_ns()
    elapsed = []
    for i in range(args.samples):
        if i and args.gap_ms:
            time.sleep(args.gap_ms / 1000)
        before = time.perf_counter_ns()
        try:
            info = client.query(3000, 128 if full else 0, full)
        except RuntimeError as exc:
            raise RuntimeError(f"{args.transport} pid={pid} units={count} clients={barrier.parties} "
                               f"full={full} request={i + 1}/{args.samples}: {exc}") from exc
        elapsed.append(time.perf_counter_ns() - before)
        if info.pid != pid or not info.running or info.running_count != count:
            raise RuntimeError("Server identity or ready count changed during sampling")
        if i + 1 < args.samples:
            del info
    return start, time.perf_counter_ns(), elapsed, info


def check_snapshot(info, count, full):
    if full:
        if len(info.dag_tasks) != count or not info.events or len(info.schedulers) != 1:
            raise RuntimeError("Incomplete scheduler or event snapshot")
        if sorted(info.schedulers[0].unit_indices) != list(range(count)):
            raise RuntimeError("Invalid scheduler membership")
    elif info.dag_tasks or info.schedulers or info.events:
        raise RuntimeError("Unexpected diagnostics in lightweight query")


def measure_queries(client, name, pid, count, args, transport):
    for clients in (1, 4):
        with contextlib.ExitStack() as stack:
            peers = [client]
            for _ in range(clients - 1):
                peers.append(stack.enter_context(vlink.LauncherClient(name, transport)))
            pool = stack.enter_context(ThreadPoolExecutor(max_workers=clients))
            for peer in peers:
                peer.query(5000)
            for full in (False, True):
                barrier = Barrier(clients)
                runs = [pool.submit(query_series, peer, pid, count, full, args, barrier) for peer in peers]
                starts, ends, batches, snapshots = zip(*(run.result() for run in runs))
                for info in snapshots:
                    check_snapshot(info, count, full)
                times = [value for batch in batches for value in batch]
                rate = len(times) * 1e9 / (max(ends) - min(starts))
                print(json.dumps(dict(case="status", transport=transport.url_prefix, units=count, clients=clients,
                                      full=full, gap_ms=args.gap_ms, rpc_per_s=rate, latency=summary(times))), flush=True)


def run_server(args, directory, placement, count):
    name = "bench-" + uuid.uuid4().hex[:12]
    mode = "plugin" if placement == "plugin" else "process"
    manifest = directory / f"{name}.toml"
    plugins = json.dumps([(args.output / "lib").as_posix()], ensure_ascii=False)
    lines = ["[launcher]", f'name = "{name}"', f"plugin_dirs = {plugins}", "[proxy]", "enabled = false", "[scheduler]",
             'mode = "deterministic"', "tick_ms = 10"]
    if placement == "shared":
        lines.extend(["[[group]]", 'name = "host"', "colocate = true"])
    for i in range(count):
        lines.extend(["[[module]]", f'name = "sensor{i}"', 'lib = "vlink_launcher_test_plugin"',
                      'class = "ProbeModule"', f'mode = "{mode}"'])
        if mode == "process":
            lines.append('group = "host"')
    manifest.write_text("\n".join(lines), encoding="utf-8")

    transport = vlink.Launcher.TransportConfig()
    transport.url_prefix = args.transport + "://"
    transport.domain_id = args.domain
    command = [str(args.output / "bin" / "vlink-launcher"), "run", str(manifest), "--plain",
               "-u", transport.url_prefix, "-d", str(args.domain)]
    start = time.perf_counter_ns()
    with subprocess.Popen(command, stdout=subprocess.DEVNULL) as process:
        try:
            ready = vlink.Launcher.wait_instance_ready(name, "", 15000, transport)
            startup = time.perf_counter_ns() - start
            if not ready.ready:
                raise RuntimeError(ready.detail)
            with vlink.LauncherClient(name, transport) as client:
                before = time.perf_counter_ns()
                info = client.query(5000, 0, False)
                first = time.perf_counter_ns() - before
                units = info.units
                pids = {unit.pid for unit in units}
                expected = count if placement == "isolated" else 1
                if (info.pid != process.pid or info.running_count != count or len(units) != count or len(pids) != expected
                        or (mode == "plugin" and pids != {-1})
                        or (mode == "process" and (min(pids) <= 0 or process.pid in pids))):
                    raise RuntimeError("Unexpected module placement")
                if placement == "plugin" and count != 4:
                    measure_queries(client, name, process.pid, count, args, transport)
                op = vlink.Launcher.ControlOp
                shared = placement == "shared"
                before = time.perf_counter_ns()
                result = client.control(op.RestartGroup if shared else op.RestartUnit, "host" if shared else "sensor0")
                restart = time.perf_counter_ns() - before
                if not result.ok:
                    raise RuntimeError(result.message)
                after = client.query(5000, 0, False)
                if after.running_count != count or (mode == "process" and after.units[0].pid in pids):
                    raise RuntimeError("Restart did not restore the target")
                before = time.perf_counter_ns()
                result = client.control(op.StopInstance)
                if not result.ok:
                    raise RuntimeError(result.message)
                if process.wait(timeout=15) != 0:
                    raise RuntimeError("Server exited with an error")
                stop = time.perf_counter_ns() - before
            print(json.dumps(dict(case="lifecycle", transport=transport.url_prefix, placement=placement,
                                  units=count, pid=process.pid, restart_units=count if shared else 1,
                                  ready_ms=startup / 1e6, first_query_ms=first / 1e6,
                                  restart_ms=restart / 1e6, stop_ms=stop / 1e6)), flush=True)
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path, help="CMake output directory with bin/ and lib/")
    parser.add_argument("--transport", default="dds", choices=("dds", "ddsc", "shm2", "zenoh"))
    parser.add_argument("--domain", type=int, default=175)
    parser.add_argument("--samples", type=int, default=250, help="queries per client per case")
    parser.add_argument("--gap-ms", type=int, default=0, help="pause between queries on each client")
    args = parser.parse_args()
    if args.samples < 1 or args.gap_ms < 0:
        parser.error("--samples must be positive and --gap-ms must be nonnegative")
    for var in ("VLINK_LAUNCHER_ANNOUNCE_URL", "VLINK_LAUNCHER_STATUS_URL", "VLINK_LAUNCHER_CONTROL_URL",
                "VLINK_LAUNCHER_NOTIFY_URL", "VLINK_DDS_BIND", "VLINK_URL_REMAP"):
        if os.getenv(var):
            parser.error(f"Unset {var} before benchmarking the selected transport")
    args.output = args.output.resolve()
    with tempfile.TemporaryDirectory(dir=args.output.parent) as tmp:
        for count in (1, 32, 128):
            run_server(args, Path(tmp), "plugin", count)
        for placement in ("plugin", "shared", "isolated"):
            run_server(args, Path(tmp), placement, 4)


if __name__ == "__main__":
    main()
