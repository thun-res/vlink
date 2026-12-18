Name:           vlink
Version:        2.5.0
Release:        1%{?dist}
Summary:        C++ communication middleware and command-line tools
License:        Apache-2.0 AND MIT
URL:            https://github.com/thun-res/vlink
Source0:        %{url}/archive/refs/tags/v%{version}.tar.gz#/%{name}-%{version}.tar.gz

BuildRequires:  gcc-c++
BuildRequires:  cmake
BuildRequires:  make
BuildRequires:  openssl-devel
BuildRequires:  paho-c-devel
BuildRequires:  sqlite-devel
BuildRequires:  libzstd-devel
Conflicts:      vlink-runtime
Provides:       bundled(argparse) = 3.2
Provides:       bundled(lzav) = 7.2
Provides:       bundled(mcap) = 2.2.0
Provides:       bundled(nlohmann-json) = 3.12.0
Provides:       bundled(robin-map) = 1.4.1
Provides:       bundled(xsimd) = 14.3.0

%description
VLink provides publish/subscribe, request/reply and field APIs for C++
applications. This package includes the runtime, intra-process and MQTT
transports, and the command-line tools.

%package devel
Summary:        Headers and CMake configuration files for VLink
Conflicts:      vlink-dev
Requires:       %{name}%{?_isa} = %{version}-%{release}

%description devel
Development files for building C and C++ applications against VLink.

%prep
%autosetup

%build
%cmake -DINSTALL_CONFIG_DIR=share/vlink -DENABLE_SYMLINKS=OFF \
    -DENABLE_EXAMPLES=OFF -DENABLE_PROXY=OFF -DENABLE_LAUNCHER=OFF \
    -DENABLE_CLI_EPROTO=OFF -DENABLE_CLI_EFBS=OFF -DENABLE_CLI_PARSE=OFF \
    -DSKIP_SHM=ON -DSKIP_SHM2=ON -DSKIP_DDS=ON -DSKIP_DDSC=ON \
    -DSKIP_ZENOH=ON -DSKIP_SOMEIP=ON -DSKIP_VSOMEIP=ON -DSKIP_FDBUS=ON
%cmake_build

%install
%cmake_install

%check
test -f %{_vpath_builddir}/output/lib/libvlink-mqtt.so
%{_vpath_builddir}/output/bin/vlink-info --help

%files
%{_bindir}/vlink-*
%{_libdir}/libvlink*.so.*
%{_libdir}/libvlink-intra.so
%{_libdir}/libvlink-mqtt.so
%{_datadir}/bash-completion/completions/vlink-*
%{_datadir}/zsh/site-functions/_vlink-*
%dir %{_datadir}/vlink
%license %{_datadir}/vlink/licenses/
%license %{_licensedir}/vlink
%{_datadir}/vlink/*.md
%{_datadir}/vlink/*.sh
%{_datadir}/vlink/*.txt
%{_datadir}/vlink/vlink-completions/
%{_datadir}/vlink/vlink-trigger/

%files devel
%{_includedir}/vlink/
%{_libdir}/cmake/vlink*/
%{_libdir}/libvlink.so
%{_libdir}/libvlink-c_api.so

%changelog
* Tue Dec 01 2026 Thun Lu <thun.lu@zohomail.cn> - 2.5.0-1
- New upstream release

* Mon Nov 30 2026 Thun Lu <thun.lu@zohomail.cn> - 2.4.0-1
- Initial packaging
