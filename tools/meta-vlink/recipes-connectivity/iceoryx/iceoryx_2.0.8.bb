SUMMARY = "Eclipse iceoryx shared memory middleware"
HOMEPAGE = "https://github.com/eclipse-iceoryx/iceoryx"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://LICENSE;md5=46d6aa0ba1fa2ed247cd8d42f20b72f4 file://NOTICE.md;md5=0d2ca153c66372f4787dfae991c07638"

SRC_URI = "git://github.com/eclipse-iceoryx/iceoryx.git;protocol=https;nobranch=1 file://iceoryx_2.0.x.patch"
SRCREV = "35311bfe5338392d65b18f148de70b803f6fc48e"
S = "${WORKDIR}/git"

inherit cmake

OECMAKE_SOURCEPATH = "${S}/iceoryx_meta"

DEPENDS = "acl cpptoml"

EXTRA_OECMAKE = " \
    -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DBINDING_C=OFF -DINTROSPECTION=OFF -DBUILD_DOC=OFF -DCCACHE=OFF -DACL_LIBRARY:STRING=acl \
"

SYSROOT_DIRS += "${bindir}"
FILES:${PN}-dev += "${prefix}/etc/roudi_config_example.toml"
