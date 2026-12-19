SUMMARY = "Fast DDS middleware"
HOMEPAGE = "https://github.com/eProsima/Fast-DDS"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=3b83ef96387f14655fc854ddc3c6bd57"

SRC_URI = "git://github.com/eProsima/Fast-DDS.git;protocol=https;nobranch=1 file://fastdds_2.10.x.patch"
SRCREV = "92a890c1dea08682d2fc83974d96cebc4b7feb9b"
S = "${WORKDIR}/git"

inherit cmake-qemu

DEPENDS = "asio openssl fastcdr foonathan-memory libtinyxml2"
RDEPENDS:${PN} += "python3-modules"

EXTRA_OECMAKE = " \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DLIB_INSTALL_DIR:PATH=${baselib} \
    -DTHIRDPARTY_UPDATE=OFF -DFORCE_CXX=17 -DTINYXML2_LIBRARY:STRING=tinyxml2 \
"

SYSROOT_DIRS += "${bindir}"
FILES:${PN} += "${prefix}/tools/fastdds ${datadir}/fastRTPS_profiles.xsd"
FILES:${PN}-dev += "${datadir}/fastrtps/cmake"
FILES:${PN}-doc += "${datadir}/fastrtps/LICENSE"
