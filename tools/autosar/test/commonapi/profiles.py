"""Produce paired test contracts and independent wire expectations."""

import argparse
from pathlib import Path
import re
import shutil
import struct
import subprocess
import xml.etree.ElementTree as ET
from typing import NamedTuple


class Profile(NamedTuple):
    order: str
    structure: int
    string: int
    array: int
    encoding: str = "utf8"
    maximum: int = 4
    alignment: int = 1


PROFILES = {
    "baseline": Profile("big", 1, 1, 1),
    "mixed": Profile("big", 4, 2, 1),
    "le8": Profile("little", 1, 1, 1),
    "lewide": Profile("little", 2, 4, 2),
    "utf16be": Profile("big", 2, 1, 4, "utf16be"),
    "utf16le": Profile("big", 4, 2, 1, "utf16le"),
    "bulk": Profile("big", 4, 2, 4, maximum=8192),
    "aligned": Profile("big", 2, 1, 2, alignment=2),
    "bewide": Profile("big", 2, 4, 2),
    "packed": Profile("big", 2, 1, 2),
}
NS = "http://autosar.org/schema/r4.0"


def prepare(name, dest, schema):
    profile = PROFILES[name]
    source = Path(__file__).resolve().parent
    dest.mkdir(parents=True, exist_ok=True)
    ET.register_namespace("", NS)
    ET.register_namespace("xsi", "http://www.w3.org/2001/XMLSchema-instance")
    matrix = ET.parse(source.parent / "autosar_r25_11_someip_matrix.arxml")
    props = matrix.find(".//{*}AP-SOMEIP-TRANSFORMATION-PROPS")
    for tag, value in [("ALIGNMENT", 8 * profile.alignment), ("SIZE-OF-STRUCT-LENGTH-FIELD", profile.structure),
                       ("SIZE-OF-STRING-LENGTH-FIELD", profile.string), ("SIZE-OF-ARRAY-LENGTH-FIELD", profile.array),
                       ("BYTE-ORDER", "MOST-SIGNIFICANT-BYTE-" + ("FIRST" if profile.order == "big" else "LAST"))]:
        props.find("{*}" + tag).text = str(value)
    ET.SubElement(props, f"{{{NS}}}STRING-ENCODING").text = {"utf8": "UTF-8", "utf16be": "UTF-16BE",
                                                            "utf16le": "UTF-16LE"}[profile.encoding]
    matrix.find(".//{*}ARRAY-SIZE").text = str(profile.maximum)
    matrix.write(dest / "matrix.arxml", encoding="utf-8", xml_declaration=True)
    vehicle = ET.parse(source.parent / "autosar_r25_11_someip_types.arxml")
    vehicle.find(".//{*}BYTE-ORDER").text = props.find("{*}BYTE-ORDER").text
    vehicle.write(dest / "vehicle.arxml", encoding="utf-8", xml_declaration=True)
    if schema:
        subprocess.run(["xmllint", "--nonet", "--noout", "--schema", schema,
                        str(dest / "matrix.arxml"), str(dest / "vehicle.arxml")], check=True)
    shutil.copyfile(source / "Matrix.fidl", dest / "Matrix.fidl")
    deployment = (source / "Matrix.fdepl").read_text()
    start, end = deployment.index("    struct SimplePayload"), deployment.index("    struct Position")
    simple = deployment[start:end]
    for key, value in [("SomeIpStructLengthWidth", profile.structure), ("SomeIpStringLengthWidth", profile.string),
                       ("SomeIpArrayLengthWidth", profile.array), ("SomeIpArrayMaxLength", profile.maximum),
                       ("SomeIpStringEncoding", profile.encoding)]:
        simple = re.sub(rf"({key} = )\w+", lambda m: m[1] + str(value), simple)
    deployment = deployment[:start] + simple + deployment[end:]
    endian = "le" if profile.order == "little" else "be"
    deployment = deployment.replace("        SomeIpMethodEndianess = le\n", "")
    for entry, key in (("method", "Method"), ("attribute", "Attribute"), ("broadcast", "Broadcast")):
        deployment = re.sub(rf"(    {entry} \w+ {{\n)", rf"\1        SomeIp{key}Endianess = {endian}\n", deployment)
    (dest / "Matrix.fdepl").write_text(deployment)


def matrix_wire(profile, full):
    text = "车éAZ" if full else ""
    encoding, bom = {"utf8": ("utf-8", "efbbbf"), "utf16be": ("utf-16be", "feff"),
                     "utf16le": ("utf-16le", "fffe")}[profile.encoding]
    string = bytes.fromhex(bom) + text.encode(encoding) + bytes(1 if profile.encoding == "utf8" else 2)
    values = (bytes([0, 128, 255, 55]) * (profile.maximum // 4)) if full else b""
    body = (0x12A5 if full else 0xFE01).to_bytes(2, profile.order) + len(string).to_bytes(profile.string, "big") + string
    body += bytes(-(profile.structure + len(body)) % profile.alignment)
    body += len(values).to_bytes(profile.array, "big") + values
    body += bytes(-(profile.structure + len(body)) % profile.alignment)
    body += (0xBEEF if full else 0x0080).to_bytes(2, profile.order)
    return (len(body).to_bytes(profile.structure, "big") + body).hex()


def vehicle_wire(profile, full):
    prefix = ">" if profile.order == "big" else "<"

    def block(data, width):
        return len(data).to_bytes(width, "big") + data

    def position(x, y):
        return block(struct.pack(prefix + "ii", x, y), 2)

    name = b"parked" if full else b""
    body = struct.pack(prefix + "IBBf", 7 if full else 0, full, int(full), 20.5 if full else 0)
    body += block(bytes.fromhex("efbbbf") + name + b"\x00", 2)
    body += position(-5, 8) if full else position(0, 0)
    body += struct.pack(prefix + "4H", *(range(10, 50, 10) if full else [0] * 4))
    body += block(position(1, 2) + position(-3, 4) if full else b"", 2)
    body += block(bytes.fromhex("deadbeef") if full else b"", 1)
    body += block(b"".join(block(struct.pack(prefix + "3H", *(range(n, n + 3) if full else [0] * 3)), 4)
                           for n in (1, 4)), 4)
    return block(body, 2).hex()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("profile", choices=PROFILES)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--schema")
    args = parser.parse_args()
    prepare(args.profile, args.destination, args.schema)
