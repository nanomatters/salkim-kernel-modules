# SPDX-License-Identifier: GPL-2.0-only
%global dkms_name ntsync-iocp

Name:           %{dkms_name}-dkms
Version:        %(awk -F'"' '/^MODULE_VERSION/ { print $2 }' "%{_sourcedir}/ntsync.c")
Release:        1%{?dist}
Summary:        Salkim ntsync kernel module with IOCP and asynchronous file reads
License:        GPL-2.0-only AND (GPL-2.0-only WITH Linux-syscall-note)
URL:            https://github.com/nanomatters/ntsync-iocp
BuildArch:      noarch

Source0:        ntsync.c
Source1:        Makefile
Source2:        ntsync.h
Source3:        dkms.conf.in
Source4:        LICENSE
Source5:        GPL-2.0
Source6:        Linux-syscall-note
Source7:        README.md
Source8:        ntsync.rst
Source9:        iocp.rst

BuildRequires:  dkms-rpm-macros >= 3.5.0
Requires:       dkms >= 3.5.0
Requires(post): dkms >= 3.5.0
Requires(preun): dkms >= 3.5.0
Requires:       make

%description
This package extends the Linux ntsync driver with I/O completion ports
and asynchronous file reads for Wine. DKMS builds the module for
installed kernels with matching development files.

%prep
%setup -q -c -T
cp -p %{SOURCE4} %{SOURCE5} %{SOURCE6} %{SOURCE7} %{SOURCE8} %{SOURCE9} .

%install
src=%{buildroot}%{_usrsrc}/%{dkms_name}-%{version}
install -d "$src/include/uapi/linux"
install -pm 0644 %{SOURCE0} %{SOURCE1} "$src/"
install -pm 0644 %{SOURCE2} "$src/include/uapi/linux/"
sed 's/@VERSION@/%{version}/' %{SOURCE3} > "$src/dkms.conf"

%post
%dkms_post

%preun
%dkms_preun

%files
%license LICENSE GPL-2.0 Linux-syscall-note
%doc README.md ntsync.rst iocp.rst
%{_usrsrc}/%{dkms_name}-%{version}
