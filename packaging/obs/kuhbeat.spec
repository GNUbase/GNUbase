# SPDX-License-Identifier: GPL-3.0-or-later
Name:           kuhbeat
Version:        0.1.0
Release:        0
Summary:        Digital audio workstation
License:        GPL-3.0-or-later
URL:            https://github.com/GNUbase/GNUbase
Source1:        %{name}.desktop
BuildRequires:  cmake >= 3.25
BuildRequires:  desktop-file-utils
BuildRequires:  gcc-c++
BuildRequires:  git-core
%if 0%{?fedora}
BuildRequires:  ninja-build
%else
BuildRequires:  ninja
%endif
BuildRequires:  pkgconfig(alsa)
BuildRequires:  pkgconfig(dbus-1)
%if 0%{?fedora}
# Fedora's JACK; two packages provide pkgconfig(jack) there.
BuildRequires:  pipewire-jack-audio-connection-kit-devel
%else
BuildRequires:  pkgconfig(jack)
%endif
BuildRequires:  pkgconfig(libpipewire-0.3)
# SDL's video, audio and input backends (ext/SDL/docs/README-linux.md), as in CI.
BuildRequires:  pkgconfig(egl)
BuildRequires:  pkgconfig(fribidi)
BuildRequires:  pkgconfig(gbm)
BuildRequires:  pkgconfig(gl)
BuildRequires:  pkgconfig(glesv2)
BuildRequires:  pkgconfig(ibus-1.0)
BuildRequires:  pkgconfig(libdecor-0)
BuildRequires:  pkgconfig(libdrm)
BuildRequires:  pkgconfig(libpulse)
BuildRequires:  pkgconfig(libthai)
BuildRequires:  pkgconfig(libudev)
BuildRequires:  pkgconfig(wayland-client)
BuildRequires:  pkgconfig(wayland-protocols)
BuildRequires:  pkgconfig(wayland-scanner)
BuildRequires:  pkgconfig(x11)
BuildRequires:  pkgconfig(xcursor)
BuildRequires:  pkgconfig(xext)
BuildRequires:  pkgconfig(xfixes)
BuildRequires:  pkgconfig(xi)
BuildRequires:  pkgconfig(xkbcommon)
BuildRequires:  pkgconfig(xrandr)
BuildRequires:  pkgconfig(xscrnsaver)
BuildRequires:  pkgconfig(xtst)
%ifarch x86_64
# The 32-bit plugin host (docs/features/plugin-bridges.md), built with -m32: the distributions' 32-bit C and C++
# libraries to build it with.
%if 0%{?fedora}
BuildRequires:  glibc-devel.i686
BuildRequires:  libstdc++-devel.i686
%else
# -m32 also needs GCC's own 32-bit files; gcc-c++-32bit brings all of them.
BuildRequires:  gcc-32bit
BuildRequires:  gcc-c++-32bit
BuildRequires:  glibc-devel-32bit
BuildRequires:  libstdc++-devel-32bit
%endif
%endif

%ifarch x86_64
# The 32-bit plugin host's libraries are the optional Recommends below, so rpmbuild must not turn the ones it
# finds with readelf into hard requirements of this package.
%global __requires_exclude_from %{_libdir}/%{name}/gnubase-pluginhost-x86$
# The 32-bit runtime libraries that the x86 plugin host needs to run, as an optional package: not everyone has
# 32-bit plugins.
%if 0%{?fedora}
Recommends:       glibc(x86-32)
Recommends:       libstdc++(x86-32)
%else
Recommends:       glibc-32bit
Recommends:       libstdc++6-32bit
%endif
%endif

%description
Open-source digital audio workstation: recording, editing, MIDI and mixing,
with third-party plugins running in separate host processes.

%prep
# The sources come from obs_scm (tar_scm can't fetch Git LFS files, and OBS has no tar service), whose archive OBS
# unpacks into the sources folder before the build.
%setup -q -c -T
cp -a %{_sourcedir}/%{name}-%{version}/. .
cp -a %{_sourcedir}/vst3sdk/. ext/vst3sdk/

%build
# The program finds its resources next to itself and starts the plugin host from its own folder, so all three go
# into one folder under %{_libdir}. On x86_64 the 32-bit plugin host is built too, next to the native one.
%ifarch x86_64
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_C_FLAGS="%{optflags}" -DCMAKE_CXX_FLAGS="%{optflags}" \
	-DGNUBASE_WARNINGS_AS_ERRORS=OFF -DGNUBASE_TEST_PLUGINS=OFF -DGNUBASE_BRIDGES=x86
%else
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
	-DCMAKE_C_FLAGS="%{optflags}" -DCMAKE_CXX_FLAGS="%{optflags}" \
	-DGNUBASE_WARNINGS_AS_ERRORS=OFF -DGNUBASE_TEST_PLUGINS=OFF
%endif
%ifarch x86_64
cmake --build build --target gnubase gnubase-pluginhost gnubase-bridge-x86 %{?_smp_mflags}
%else
cmake --build build --target gnubase gnubase-pluginhost %{?_smp_mflags}
%endif

%install
install -Dm755 build/bin/gnubase %{buildroot}%{_libdir}/%{name}/gnubase
install -Dm755 build/bin/gnubase-pluginhost %{buildroot}%{_libdir}/%{name}/gnubase-pluginhost
%ifarch x86_64
install -Dm755 build/bin/gnubase-pluginhost-x86 %{buildroot}%{_libdir}/%{name}/gnubase-pluginhost-x86
%endif
cp -r resources %{buildroot}%{_libdir}/%{name}/
mkdir -p %{buildroot}%{_bindir}
ln -s %{_libdir}/%{name}/gnubase %{buildroot}%{_bindir}/%{name}
install -Dm644 %{SOURCE1} %{buildroot}%{_datadir}/applications/%{name}.desktop
install -Dm644 packaging/obs/kuhbeat-mime.xml %{buildroot}%{_datadir}/mime/packages/%{name}.xml
install -Dm644 art/icon/programicon.png %{buildroot}%{_datadir}/pixmaps/%{name}.png

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/%{name}.desktop
%{buildroot}%{_libdir}/%{name}/gnubase --version
%ifarch x86_64
# The x86 plugin host is a 32-bit program.
readelf -h build/bin/gnubase-pluginhost-x86 | grep -q 'Class:.*ELF32'
%endif

%files
%license LICENSE
%doc README.md
%{_bindir}/%{name}
%{_libdir}/%{name}
%{_datadir}/applications/%{name}.desktop
%{_datadir}/mime/packages/%{name}.xml
%{_datadir}/pixmaps/%{name}.png

%changelog
