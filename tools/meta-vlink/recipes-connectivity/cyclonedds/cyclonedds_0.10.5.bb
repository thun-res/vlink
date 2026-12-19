SUMMARY = "Eclipse Cyclone DDS middleware"
HOMEPAGE = "https://github.com/eclipse-cyclonedds/cyclonedds"
LICENSE = "EPL-2.0 | BSD-3-Clause"
LIC_FILES_CHKSUM = "file://LICENSE;md5=ca2dafd1f07f3cd353d0454d3c4d9e80 file://NOTICE.md;md5=dd74eb5ac85b5543ff90324126950634"

SRC_URI = "git://github.com/eclipse-cyclonedds/cyclonedds.git;protocol=https;nobranch=1 file://cyclonedds_0.10.x.patch"
SRCREV = "2cdd114cbd18340c606573b4cc8dc20cc161ec5a"
S = "${WORKDIR}/git"

inherit cmake

EXTRA_OECMAKE = " \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBUILD_IDLC=OFF \
    -DBUILD_DDSPERF=OFF \
    -DENABLE_SECURITY=OFF \
    -DENABLE_SSL=OFF \
    -DCYCLONEDDS_DISABLE_SSL=ON \
"
