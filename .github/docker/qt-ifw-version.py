"""Resolve the Qt Installer Framework repository, version and archive for a host."""

import re
import sys
import xml.etree.ElementTree as ET
from urllib.request import urlopen


root = f"https://download.qt.io/online/qtsdkrepository/{sys.argv[1]}/ifw"
with urlopen(f"{root}/", timeout=30) as response:
    series = re.findall(r'href="tools_ifw_([0-9]+)/"', response.read().decode())
if not series:
    sys.exit(f"No QtIFW releases found in {root}")

repo = f"{root}/tools_ifw_{max(series, key=int)}"
with urlopen(f"{repo}/Updates.xml", timeout=30) as response:
    package = ET.parse(response).find("PackageUpdate[DownloadableArchives]")

if package is None:
    sys.exit(f"No QtIFW archive found in {repo}/Updates.xml")
name = package.findtext("Name", "")
version = package.findtext("Version", "")
archive = package.findtext("DownloadableArchives", "")
if not all(re.fullmatch(r"[\w.-]+", value) for value in (name, version, archive)):
    sys.exit(f"Invalid QtIFW package in {repo}/Updates.xml")
print(f"{repo}/{name}", version, archive)
