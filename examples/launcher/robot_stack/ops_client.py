#!/usr/bin/env python3
"""
Production-style Python ops client for a live VLink Launcher stack.

Demonstrates:
1. Configuring TransportConfig (url_prefix / domain_id / security / security_key)
2. Discovering instances via Launcher.list_instances() and waiting for readiness
3. Persistent LauncherClient queries (units, limits, DAG latency diagnostics, lifecycle events)
4. Live single-unit / functional-group hot restart with request_id correlation
"""

import argparse
import sys

import vlink


def main() -> int:
    parser = argparse.ArgumentParser(description="VLink Launcher Python Ops Client")
    parser.add_argument("target", nargs="?", default="robot-stack-demo", help="Launcher instance name or PID")
    parser.add_argument("-u", "--url-prefix", default="", help="Internal VLink URL prefix (e.g. dds://, shm2://ns/)")
    parser.add_argument("-d", "--domain-id", type=int, default=None, help="Internal VLink domain ID (0..255)")
    parser.add_argument("--no-security", action="store_true", help="Disable internal channel encryption")
    parser.add_argument("-k", "--key", default="", help="Optional VLink security key")
    parser.add_argument("--restart-unit", help="Hot-restart a single unit")
    parser.add_argument("--restart-group", help="Hot-restart a functional group")
    args = parser.parse_args()
    if args.domain_id is not None and not 0 <= args.domain_id <= 255:
        parser.error("Invalid --domain-id value (expected 0..255)")
    if args.restart_unit == "" or args.restart_group == "":
        parser.error("A restart target cannot be empty")

    vlink.Logger.init("launcher_py_ops")

    tr = vlink.Launcher.TransportConfig()
    if args.url_prefix:
        tr.url_prefix = args.url_prefix
    if args.domain_id is not None:
        tr.domain_id = args.domain_id
    if args.no_security:
        tr.security = False
    if args.key:
        tr.security_key = args.key

    print("=== 1. Discover Live Instances ===")
    try:
        instances = vlink.Launcher.list_instances(tr)
    except RuntimeError as exc:
        print(f"Discovery failed: {exc}", file=sys.stderr)
        return 1

    for inst in instances:
        print(
            f"  instance={inst.name} pid={inst.pid} phase={inst.phase} "
            f"proxy={'on' if inst.proxy_enabled else 'off'} units={inst.running_count}/{inst.unit_count}"
        )

    restart = bool(args.restart_unit or args.restart_group)
    if not restart:
        result = vlink.Launcher.wait_instance_ready(args.target, "", 5000, tr)
        if not result.ready:
            print(f"wait_instance_ready failed: {result.detail}", file=sys.stderr)
            return 1
        print(f"=== 2. Ready ===\n  {result.detail}")

    with vlink.LauncherClient(args.target, tr) as client:
        try:
            info = client.query(4000, max_events=0 if restart else 10)
        except RuntimeError as exc:
            print(f"Failed to query instance '{args.target}': {exc}", file=sys.stderr)
            return 1

        print("=== 3. Units & DAG Diagnostics ===")
        for u in info.units:
            print(
                f"  unit={u.name} group={u.group or '-'} state={u.state} "
                f"pid={u.pid} limits={u.limit_status or '-'} status={u.status_text!r}"
            )
        for d in info.dag_tasks:
            print(f"  dag[{d.scheduler}] {d.name} runs={d.runs} last={d.last_us}us max={d.max_us}us")

        if args.restart_unit:
            res = client.control(vlink.Launcher.ControlOp.RestartUnit, args.restart_unit, 10000)
            print(f"=== 4. Restart Unit '{args.restart_unit}' ===\n  ok={res.ok} code={res.code} req={res.request_id} msg={res.message}")
            if not res.ok:
                return 1

        if args.restart_group:
            res = client.control(vlink.Launcher.ControlOp.RestartGroup, args.restart_group, 10000)
            print(f"=== 4. Restart Group '{args.restart_group}' ===\n  ok={res.ok} code={res.code} req={res.request_id} msg={res.message}")
            if not res.ok:
                return 1

        if restart:
            try:
                info = client.query(2000, max_events=10, include_dag=False)
            except RuntimeError as exc:
                print(f"Post-restart query failed for '{args.target}': {exc}", file=sys.stderr)
                return 1

    print("=== 5. Recent Lifecycle Events ===")
    for ev in info.events:
        print(f"  #{ev.seq} [{ev.event}] unit={ev.unit} group={ev.group} {ev.detail}")

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
