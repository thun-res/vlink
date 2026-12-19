SUMMARY = "SOME/IP protocol library"
HOMEPAGE = "https://github.com/vtz/opensomeip"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=0e347b6a448aa0c023dc41cc387bbd45"

SRC_URI = "git://github.com/vtz/opensomeip.git;protocol=https;nobranch=1 file://opensomeip_0.2.x.patch"
SRCREV = "6924ab0709215fe57302f5f6134ec5f0b68eb0d3"
S = "${WORKDIR}/git"

inherit cmake

EXTRA_OECMAKE = "-DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON"
