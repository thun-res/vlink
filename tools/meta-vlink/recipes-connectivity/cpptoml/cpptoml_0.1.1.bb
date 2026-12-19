SUMMARY = "C++ TOML parser"
HOMEPAGE = "https://github.com/skystrife/cpptoml"
LICENSE = "MIT"
LIC_FILES_CHKSUM = "file://LICENSE;md5=8739ce451f437fa9493b37a405fb16f1"

SRC_URI = "git://github.com/skystrife/cpptoml.git;protocol=https;nobranch=1 file://cpptoml_0.1.x.patch"
SRCREV = "fededad7169e538ca47e11a9ee9251bc361a9a65"
S = "${WORKDIR}/git"

inherit cmake

EXTRA_OECMAKE = "-DCPPTOML_BUILD_EXAMPLES=OFF"
