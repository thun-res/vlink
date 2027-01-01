Name:           vlink
Version:        2.6.0
Release:        1%{?dist}
Summary:        C++ communication middleware and command-line tools
License:        Apache-2.0 AND MIT AND Zlib AND BSL-1.0 AND BSD-3-Clause AND (EPL-2.0 OR BSD-3-Clause)
URL:            https://github.com/thun-res/vlink
Source0:        %{url}/archive/refs/tags/v%{version}.tar.gz#/%{name}-%{version}.tar.gz
Source1:        https://github.com/leethomason/tinyxml2/archive/refs/tags/10.1.0.zip
Source2:        https://github.com/skystrife/cpptoml/archive/refs/tags/v0.1.1.zip
Source3:        https://github.com/foonathan/memory/archive/refs/tags/v0.7-4.zip
Source4:        https://github.com/eProsima/Fast-CDR/archive/refs/tags/v1.1.1.zip
Source5:        https://github.com/eProsima/Fast-DDS/archive/refs/tags/v2.10.7.zip
Source6:        https://github.com/eclipse-cyclonedds/cyclonedds/archive/refs/tags/0.10.5.zip
Source7:        https://github.com/eclipse-iceoryx/iceoryx/archive/refs/tags/v2.0.8.zip
Source8:        https://github.com/vtz/opensomeip/archive/refs/tags/v0.2.2.zip
Source9:        https://github.com/protocolbuffers/protobuf/archive/refs/tags/v21.12.zip
Source10:       https://github.com/google/flatbuffers/archive/refs/tags/v25.12.19.zip

BuildRequires:  gcc-c++
BuildRequires:  glibc-static
BuildRequires:  libstdc++-static
BuildRequires:  cmake
BuildRequires:  make
BuildRequires:  openssl-devel
BuildRequires:  libacl-devel
BuildRequires:  patch
BuildRequires:  sqlite-devel
BuildRequires:  libzstd-devel
Conflicts:      vlink-runtime
Provides:       bundled(argparse) = 3.2
Provides:       bundled(asio) = 1.28.2
Provides:       bundled(bitsery) = 5.2.5
Provides:       bundled(cpptoml) = 0.1.1
Provides:       bundled(cyclonedds) = 0.10.5
Provides:       bundled(exprtk) = 0.0.3
Provides:       bundled(fast-cdr) = 1.1.1
Provides:       bundled(fast-dds) = 2.10.7
Provides:       bundled(flatbuffers) = 25.12.19
Provides:       bundled(foonathan-memory) = 0.7-4
Provides:       bundled(iceoryx) = 2.0.8
Provides:       bundled(lzav) = 7.2
Provides:       bundled(mcap) = 2.2.0
Provides:       bundled(nlohmann-json) = 3.12.0
Provides:       bundled(opensomeip) = 0.2.2
Provides:       bundled(protobuf) = 3.21.12
Provides:       bundled(tinyxml2) = 10.1.0
Provides:       bundled(tomlplusplus) = 3.5.3
Provides:       bundled(unordered_dense) = 5.5.0
Provides:       bundled(websocketpp) = 0.8.2
Provides:       bundled(xsimd) = 14.3.0

%description
VLink provides publish/subscribe, request/reply and field APIs for C++
applications. This package includes the runtime, intra-process, shared memory,
Fast DDS, Cyclone DDS and SOME/IP transports, and the command-line tools.

%package devel
Summary:        Headers and CMake configuration files for VLink
Conflicts:      vlink-dev
Requires:       %{name}%{?_isa} = %{version}-%{release}

%description devel
Development files for building C and C++ applications against VLink.

%prep
%autosetup
for url in %{SOURCEURL1} %{SOURCEURL2} %{SOURCEURL3} %{SOURCEURL4} \
           %{SOURCEURL5} %{SOURCEURL6} %{SOURCEURL7} %{SOURCEURL8} \
           %{SOURCEURL9} %{SOURCEURL10}; do
    install -Dm644 "%{_sourcedir}/${url##*/}" "cpm/${url#https://github.com/}"
done

%build
%cmake -DINSTALL_CONFIG_DIR=share/vlink -DENABLE_SYMLINKS=OFF -DENABLE_COMPLETIONS=ON \
    -DENABLE_CPM=ON -DENABLE_CPM_PROTOBUF=ON -DENABLE_CPM_FLATBUFFERS=ON \
    -DSKIP_VSOMEIP=ON -DSKIP_MQTT=ON -DENABLE_IOX_ROUDI=OFF -DENABLE_WEBVIZ=ON \
    -DSKIP_SHM2=ON -DSKIP_ZENOH=ON -DSKIP_FDBUS=ON \
    -DCPM_SOURCE_CACHE=OFF -DCPM_GITHUB_URL=file://$PWD/cpm
%cmake_build

%install
%cmake_install

%check
%{_vpath_builddir}/output/bin/vlink-info --help

%files
%{_bindir}/vlink-*
%{_libdir}/libvlink*.so.*
%{_libdir}/libvlink-launcher_log.so
%{_libdir}/libvlink-intra.so
%{_libdir}/libvlink-shm.so
%{_libdir}/libvlink-dds.so
%{_libdir}/libvlink-ddsc.so
%{_libdir}/libvlink-someip.so
%{_datadir}/bash-completion/completions/vlink-*
%{_datadir}/zsh/site-functions/_vlink-*
%dir %{_datadir}/vlink
%license %{_datadir}/vlink/licenses/
%license %{_licensedir}/vlink
%{_datadir}/vlink/*.md
%{_datadir}/vlink/*.sh
%{_datadir}/vlink/*.txt
%{_datadir}/vlink/vlink-*/

%files devel
%{_includedir}/vlink/
%{_libdir}/cmake/vlink*/
%{_libdir}/libvlink.so
%{_libdir}/libvlink-*_api.so
%{_libdir}/libvlink-*_server.so

%changelog
* Fri Jan 01 2027 Thun Lu <thun.lu@zohomail.cn> - 2.6.0-1
- New upstream release

* Sat Dec 19 2026 Thun Lu <thun.lu@zohomail.cn> - 2.5.1-1
- New upstream release

* Tue Dec 01 2026 Thun Lu <thun.lu@zohomail.cn> - 2.5.0-1
- New upstream release

* Mon Nov 30 2026 Thun Lu <thun.lu@zohomail.cn> - 2.4.0-1
- Initial packaging
