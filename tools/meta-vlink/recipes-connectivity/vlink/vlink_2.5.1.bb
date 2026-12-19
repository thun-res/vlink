SUMMARY = "C++ communication middleware and command-line tools"
HOMEPAGE = "https://github.com/thun-res/vlink"
LICENSE = "Apache-2.0 & MIT & Zlib & BSL-1.0 & BSD-3-Clause & (EPL-2.0 | BSD-3-Clause)"
LIC_FILES_CHKSUM = "file://LICENSE;md5=3b83ef96387f14655fc854ddc3c6bd57"

SRC_URI = "git://github.com/thun-res/vlink.git;protocol=https;nobranch=1"
SRCREV = "refs/tags/v${PV}"
S = "${WORKDIR}/git"

inherit cmake

DEPENDS = " \
    acl openssl sqlite3 zstd \
    protobuf protobuf-native flatbuffers flatbuffers-native \
    fastcdr fastdds cyclonedds iceoryx opensomeip \
"
RDEPENDS:${PN} += "bash"

export VLINK_PROTOC_PROGRAM = "${STAGING_BINDIR_NATIVE}/protoc"
export VLINK_FLATC_PROGRAM = "${STAGING_BINDIR_NATIVE}/flatc"

EXTRA_OECMAKE = " \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
    -DINSTALL_CONFIG_DIR=share/vlink -DENABLE_SYMLINKS=OFF -DENABLE_COMPLETIONS=ON \
    -DSKIP_VSOMEIP=ON -DSKIP_MQTT=ON -DENABLE_IOX_ROUDI=OFF -DENABLE_WEBVIZ=ON \
    -DSKIP_SHM2=ON -DSKIP_ZENOH=ON -DSKIP_FDBUS=ON \
"

VLINK_STATIC_DEPS = "cpptoml cyclonedds fastcdr fastdds foonathan-memory iceoryx opensomeip"
do_install[depends] += "${@' '.join(dep + ':do_populate_lic' for dep in d.getVar('VLINK_STATIC_DEPS').split())}"

do_install:append() {
    sed -i 's|${STAGING_BINDIR_TOOLCHAIN}/||' ${D}${datadir}/vlink/vlink-options.txt

    licenses=${D}${datadir}/vlink/licenses
    for dep in ${VLINK_STATIC_DEPS}; do
        install -Dm644 ${LICENSE_DIRECTORY}/${LICENSE_DEPLOY_PATHCOMPONENT}/$dep/LICENSE $licenses/$dep/LICENSE
    done
    mv $licenses/foonathan-memory $licenses/foonathan_memory
    for dep in cyclonedds iceoryx; do
        install -m644 ${LICENSE_DIRECTORY}/${LICENSE_DEPLOY_PATHCOMPONENT}/$dep/NOTICE.md $licenses/$dep/
    done
    for dep in cyclonedds fastdds iceoryx opensomeip; do
        install -m644 ${S}/packup/patch/${dep}_*.NOTICE.md $licenses/$dep/MODIFICATIONS.md
    done
}

PACKAGE_BEFORE_PN += "${PN}-examples"
FILES:${PN}-examples = "${bindir}/sample_*"
FILES_SOLIBSDEV = "${libdir}/libvlink.so ${libdir}/libvlink-*_api.so ${libdir}/libvlink-*_server.so"
FILES:${PN} += " \
    ${libdir}/libvlink-intra.so ${libdir}/libvlink-shm.so ${libdir}/libvlink-dds*.so ${libdir}/libvlink-someip.so \
    ${libdir}/libvlink-launcher_log.so ${datadir}/licenses/vlink ${datadir}/bash-completion ${datadir}/zsh \
"
INSANE_SKIP:${PN} += "dev-so"
