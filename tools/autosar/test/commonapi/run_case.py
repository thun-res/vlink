"""Run one CTest case inside its user and network namespaces on Linux."""

import argparse
import json
import os
import signal
import socket
import subprocess
import time
import xml.etree.ElementTree as ET
from contextlib import ExitStack
from pathlib import Path


from profiles import PROFILES, matrix_wire, vehicle_wire

METHODS = {"udp": "0001", "tcp": "0002", "burst": "0002", "oneway": "0003", "vehicle": "0006",
           "event": "8001", "event_tcp": "8003", "ucm": "0008", "advanced": "0007", "hello_echo": "7d00", "hello_event": "8001",
           "rediscover": "0001", "instance_mismatch": "0001", "field_initial": "8002"}
RELIABLE = {"tcp", "event_tcp", "burst", "vehicle"}


def launch(stack, args, **kwargs):
    proc = subprocess.Popen(args, **kwargs)

    def stop():
        if proc.poll() is None:
            proc.kill()
        proc.wait()

    stack.callback(stop)
    return proc


def check_wire(capture_path, server, mode, profile):
    transport = "tcp" if mode in RELIABLE else "udp"
    decoded = subprocess.check_output(["tshark", "-n", "-r", str(capture_path), "-d", "udp.port==30490,someip",
                                       "-d", f"{transport}.port==31542,someip", "-Y", "someip", "-T", "pdml"])
    server_ip, client_ip = ("10.77.0.1", "10.77.0.2") if server == "vlink" else ("10.77.0.2", "10.77.0.1")
    encode = vehicle_wire if mode == "vehicle" else matrix_wire
    payloads = [encode(profile, full) for full in (False, True)]
    if mode == "hello_event":
        payloads = ["00000000", "000000030080ff"]
    elif mode in ("ucm", "hello_echo"):
        payloads = []
        records = (("", "0"), ("定位", "2.5.0-rc1")) if mode == "ucm" else (("",), ("你好, SOME/IP",))
        for record in records:
            strings = [bytes.fromhex("efbbbf") + text.encode() + bytes(1) for text in record]
            payloads.append(b"".join(len(value).to_bytes(4, "big") + value for value in strings).hex())
    elif mode == "advanced":
        # UTF-16BE title, map, array, and discriminated union.
        bodies = ("0004feff0000 00000000 00000000 0002 01 5678",
                  "000afeff8f66d801dc370000 00000006123401020304 0000000411223344 0004 02 deadbeef")
        payloads = [(len(body).to_bytes(2, "big") + body).hex() for body in map(bytes.fromhex, bodies)]
    hello = mode in ("hello_echo", "hello_event")
    service_id = "0065" if hello else "5241"
    group = {"event_tcp": "0003", "field_initial": "0002"}.get(mode, "0001")
    required_sd = {(server_ip, "01")}
    expected = set()
    method = METHODS.get(mode)
    if mode == "instance_mismatch":
        required_sd.add((client_ip, "00"))
    elif mode in ("event", "event_tcp", "field_initial", "hello_event"):
        required_sd.update(((client_ip, "06"), (server_ip, "07")))
        for value in payloads[1:] if mode == "field_initial" else payloads:
            expected.add((server_ip, method, "02", value))
    elif mode == "field_rw":
        expected.add((client_ip, "0004", "00", ""))
        for value in payloads:
            expected.update(((server_ip, "0004", "80", value), (client_ip, "0005", "00", value),
                             (server_ip, "0005", "80", value)))
    elif mode == "oneway":
        expected.update((client_ip, method, "01", value) for value in payloads)
    elif mode == "burst":
        for i in range(32):
            value = payloads[i % 2]
            for src, kind, sequence in ((client_ip, "00", i), (server_ip, "80", i | 0x8000)):
                expected.add((src, method, kind, value[:2] + sequence.to_bytes(2, profile.order).hex() + value[6:]))
    else:
        expected.update((src, method, kind, value) for src, kind in ((client_ip, "00"), (server_ip, "80"))
                        for value in payloads)
    seen = set()
    calls = {}
    responses = {}
    frames = []
    offers = []
    bad_headers = []

    def field(node, name):
        item = node.find(f".//field[@name='{name}']")
        return item.get("value") if item is not None else None

    for packet in ET.fromstring(decoded).findall("packet"):
        src = packet.find(".//field[@name='ip.src']").get("show")
        for entry in packet.findall(".//field[@name='someipsd.entry']"):
            if field(entry, "someipsd.entry.serviceid") != service_id:
                continue
            instance = "0002" if mode == "instance_mismatch" and src == "10.77.0.1" else "0001"
            if hello:
                instance = "001d"
            kind = field(entry, "someipsd.entry.type")
            entry_instance = field(entry, "someipsd.entry.instanceid")
            if entry_instance != instance and not (kind == "00" and entry_instance == "ffff"):
                continue
            ttl = int(field(entry, "someipsd.entry.ttl"), 16)
            if src == server_ip and kind == "01" and field(entry, "someipsd.entry.majorver") == "01":
                stamp = packet.find(".//field[@name='frame.time_epoch']").get("show")
                offers.append((float(stamp), ttl))
                if ttl:
                    required_sd.discard((src, kind))
            if ttl and (kind == "00" or field(entry, "someipsd.entry.eventgroupid") == group):
                required_sd.discard((src, kind))

        for message in packet.findall("proto[@name='someip']"):
            if field(message, "someip.serviceid") != service_id:
                continue
            method_id = field(message, "someip.methodid")
            kind = field(message, "someip.messagetype")
            value = field(message, "someip.payload") or ""
            code = field(message, "someip.returncode")
            version = field(message, "someip.interfaceversion")
            actual_transport = "tcp" if packet.find("proto[@name='tcp']") is not None else "udp"
            request_id = (method_id, field(message, "someip.clientid"), field(message, "someip.sessionid"))
            frames.append(f"{src} {actual_transport} {':'.join(request_id)} type={kind} rc={code} "
                          f"v={version} len={len(value)//2} data={value[:96]}")
            if actual_transport != transport or code != "00" or version != "01":
                bad_headers.append(frames[-1])
            seen.add((src, method_id, kind, value))
            if kind == "00":
                calls[request_id] = value
            elif kind == "80":
                responses[request_id] = value
    capture_path.with_name("wire.txt").write_text("\n".join(frames) + "\n")
    if required_sd or seen != expected:
        raise ValueError(f"{capture_path}: missing SD={required_sd}, missing data={len(expected - seen)}, "
                         f"unexpected data={len(seen - expected)}; see wire.txt")
    if mode == "rediscover":
        withdrawn = any(next_ttl and (ttl == 0 or next_time - time >= ttl)
                        for (time, ttl), (next_time, next_ttl) in zip(offers, offers[1:]))
        if not withdrawn:
            raise ValueError(f"No StopOffer or expired offer followed by a fresh offer: {offers}")
    if mode == "burst":
        if len(calls) != 32 or calls.keys() != responses.keys():
            raise ValueError("Missing or reused request ID in 32 asynchronous calls")
        for key, request in calls.items():
            reply = responses[key]
            if int(request[2:6], 16) ^ int(reply[2:6], 16) != 0x8000 or request[6:] != reply[6:]:
                raise ValueError(f"Mismatched asynchronous response {key}")
    elif mode in ("tcp", "udp", "vehicle", "field_rw", "advanced", "ucm", "rediscover", "hello_echo"):
        count = 4 if mode == "field_rw" else 2
        if len(calls) != count or calls.keys() != responses.keys():
            raise ValueError(f"Expected {count} complete request/response pairs")
    if bad_headers:
        raise ValueError(f"Unexpected SOME/IP header: {bad_headers[0]}")



def run(server, mode, binaries, profile):
    if socket.if_nameindex() != [(1, "lo")]:
        raise RuntimeError("Start this scenario through CTest in its private network namespace")

    case_dir = binaries / f"{server}_server_{mode}"
    case_dir.mkdir(exist_ok=True)
    with ExitStack() as stack:
        # The handshake ensures the second network namespace exists before moving its veth.
        remote = launch(stack, ["unshare", "-n", "sh", "-c", "echo ready; exec sleep infinity"], stdout=subprocess.PIPE)
        if remote.stdout.readline() != b"ready\n":
            raise RuntimeError("Could not create the CommonAPI network namespace")
        peer = ["nsenter", "-t", str(remote.pid), "-n"]
        subprocess.run(["ip", "link", "add", "vl0", "type", "veth", "peer", "name", "ca0"], check=True)
        subprocess.run(["ip", "link", "set", "ca0", "netns", str(remote.pid)], check=True)
        for prefix, link, addr in [([], "vl0", "10.77.0.1"), (peer, "ca0", "10.77.0.2")]:
            for command in (["link", "set", "lo", "up"], ["addr", "add", addr + "/24", "dev", link],
                            ["link", "set", link, "up"], ["route", "add", "224.0.0.0/4", "dev", link]):
                subprocess.run(prefix + ["ip"] + command, check=True)

        hello = mode in ("hello_echo", "hello_event")
        service = {"service": "0x0065" if hello else "0x5241", "instance": "0x001d" if hello else "0x0001", "reliable" if mode in RELIABLE else "unreliable": "31542"}
        config = {
            "unicast": "10.77.0.2",
            "network": f"matrix-{os.getpid()}",
            "routing": "matrix-peer",
            "applications": [{"name": "matrix-peer", "id": "0x4251"}],
            "logging": {"level": "info", "console": "true", "dlt": "false"},
            "services": [service] if server == "commonapi" else [],
            "service-discovery": {"enable": "true", "multicast": "239.77.0.1", "port": "30490",
                                  "protocol": "udp", "ttl": "3", "cyclic_offer_delay": "300"},
        }
        config_path = case_dir / "vsomeip.json"
        config_path.write_text(json.dumps(config, indent=2))
        env = dict(os.environ, VSOMEIP_CONFIGURATION=str(config_path), VSOMEIP_APPLICATION_NAME="matrix-peer",
                   VLINK_SOMEIP_LOCAL_IP="10.77.0.1", VLINK_SOMEIP_LOCAL_PORT="31542" if server == "vlink" else "0",
                   VLINK_SOMEIP_SD="true", VLINK_SOMEIP_SD_MULTICAST_IP="239.77.0.1", VLINK_SOMEIP_SD_MULTICAST_PORT="30490",
                   VLINK_SOMEIP_TRANSPORT="tcp" if mode in RELIABLE else "udp", VLINK_SOMEIP_INTERFACE_VERSION="1")

        capture = launch(stack, ["tcpdump", "--immediate-mode", "-Z", "root", "-U", "-n", "-i", "vl0", "-w", str(case_dir / "wire.pcap")],
                         stderr=subprocess.PIPE)
        for line in iter(capture.stderr.readline, b""):
            if b"listening on" in line:
                break
        else:
            raise RuntimeError("tcpdump failed to open vl0")

        def endpoint(name, role, append=False):
            log = stack.enter_context((case_dir / f"{name}.log").open("a" if append else "w"))
            return launch(stack, (peer if name == "commonapi" else []) + [str(binaries / f"{name}_peer"), role, mode],
                          env=env, stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)

        provider = endpoint(server, "server")
        def wait_marker(name, marker, proc):
            deadline = time.monotonic() + 9
            while marker not in (case_dir / f"{name}.log").read_text():
                if proc.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f"{name}: missing {marker} in {case_dir}")
                time.sleep(0.02)

        if mode == "field_initial":
            wait_marker(server, "FIELD_READY", provider)
        consumer = "commonapi" if server == "vlink" else "vlink"
        client = endpoint(consumer, "client")
        if mode == "rediscover":
            wait_marker(consumer, "FIRST_REPLY", client)
            provider.stdin.close()
            if provider.wait(timeout=5):
                raise RuntimeError("First provider failed during withdrawal")
            wait_marker(consumer, "SERVICE_LOST", client)
            provider = endpoint(server, "server", append=True)
        deadline = time.monotonic() + 20
        while client.poll() is None and provider.poll() is None and time.monotonic() < deadline:
            if mode in ("event", "event_tcp", "hello_event"):
                provider.stdin.write(b"publish\n")
                provider.stdin.flush()
            time.sleep(0.1)

        client.stdin.close()
        provider.stdin.close()
        client_rc = client.wait(timeout=3)
        server_rc = provider.wait(timeout=5)
        capture.send_signal(signal.SIGINT)
        capture.wait(timeout=3)
        print(f"client={client_rc}, server={server_rc}, capture={capture.returncode}; evidence in {case_dir}", flush=True)
        check_wire(case_dir / "wire.pcap", server, mode, PROFILES[profile])
        if client_rc or server_rc or capture.returncode:
            raise RuntimeError(f"client={client_rc}, server={server_rc}, capture={capture.returncode}; see {case_dir}")
        print(f"{server} server, {mode}: peers, discovery and wire payloads passed; evidence in {case_dir}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("server", choices=("vlink", "commonapi"))
    parser.add_argument("mode", choices=(*METHODS, "field_rw"))
    parser.add_argument("binaries", type=Path)
    parser.add_argument("--profile", choices=PROFILES, default="baseline")
    args = parser.parse_args()
    run(args.server, args.mode, args.binaries.resolve(), args.profile)
