#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail

usage() {
    echo 'Usage: ./install.sh [--build-only]'
}

build_only=0
case "$#:$*" in
    0:) ;;
    1:--build-only) build_only=1 ;;
    1:-h|1:--help) usage; exit 0 ;;
    *) usage >&2; exit 2 ;;
esac

if (( EUID == 0 )); then
    echo 'Run ./install.sh as your regular user. The package manager will request privileges.' >&2
    exit 1
fi

if [[ -r /etc/os-release ]]; then
    . /etc/os-release
else
    . /usr/lib/os-release
fi

case " ${ID:-} ${ID_LIKE:-} " in
    *" devario "*) builder=shelly ;;
    *" arch "*|*" cachyos "*) builder=makepkg ;;
    *" fedora "*) builder=rpmbuild ;;
    *) echo "Unsupported distribution: ${ID:-unknown}" >&2; exit 1 ;;
esac

unset CDPATH
cd -- "$(dirname -- "$0")"
export PKGDEST="$PWD/packages"
mkdir -p "$PKGDEST"

# RPM expands source paths in its build scripts without quoting spaces.
parent=$PKGDEST
if [[ $builder == rpmbuild ]]; then
    parent=${TMPDIR:-/var/tmp}
fi
work=$(mktemp -d "$parent/ntsync-build.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT

if [[ $builder == rpmbuild ]]; then
    deps=(make rpm-build dkms-rpm-macros)
    if (( !build_only )) && ! rpm -q --quiet "${deps[@]}"; then
        sudo dnf install "${deps[@]}"
    fi

    make rpm RPM_TOPDIR="$work"
    rpms=("$work"/RPMS/noarch/ntsync-iocp-dkms-*.noarch.rpm)
    if (( ${#rpms[@]} != 1 )) || [[ ! -f ${rpms[0]} ]]; then
        echo 'Expected one ntsync-iocp-dkms RPM.' >&2
        exit 1
    fi
    name=${rpms[0]##*/}
    mv -- "${rpms[0]}" "$PKGDEST/"
    if (( !build_only )); then
        action=install
        if rpm -q --quiet "${name%.rpm}"; then
            action=reinstall
        fi
        sudo dnf "$action" "$PKGDEST/$name"
    fi
else
    # Shelly confines even the pkgver lookup to the PKGBUILD directory.
    cp --parents PKGBUILD Makefile ntsync.c include/uapi/linux/ntsync.h dkms.conf.in \
        LICENSE LICENSES/preferred/GPL-2.0 LICENSES/exceptions/Linux-syscall-note \
        README.md Documentation/ntsync.rst Documentation/iocp.rst "$work/"
    cd "$work"
    args=()
    if [[ $builder == shelly ]]; then
        (( build_only )) || args=(--sync-deps --install)
        shelly build --reviewed --package-destination "$PKGDEST" "${args[@]}"
    else
        (( build_only )) || args=(--syncdeps --install)
        makepkg --clean --force "${args[@]}"
    fi
fi

echo "Packages saved in $PKGDEST"
