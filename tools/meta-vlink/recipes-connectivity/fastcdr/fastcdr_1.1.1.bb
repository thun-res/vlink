SUMMARY = "Fast CDR serialization library"
HOMEPAGE = "https://github.com/eProsima/Fast-CDR"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=3b83ef96387f14655fc854ddc3c6bd57"

SRC_URI = "git://github.com/eProsima/Fast-CDR.git;protocol=https;nobranch=1"
SRCREV = "79034525e9a7a421ebe5cf2afb3d85d8b6723683"
S = "${WORKDIR}/git"

inherit cmake

EXTRA_OECMAKE = "-DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON"

FILES:${PN}-doc += "${datadir}/fastcdr"
