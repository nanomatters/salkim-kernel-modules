# SPDX-License-Identifier: GPL-2.0-only
# Maintainer: Erhan Bilgili

_module=ntsync-iocp
pkgname="$_module-dkms"
pkgver=$(awk -F'"' '/^MODULE_VERSION\(/ { print $2 }' "$startdir/ntsync.c")
pkgrel=1
pkgdesc='Salkim ntsync kernel module with IOCP and asynchronous file reads'
arch=(any)
url='https://github.com/nanomatters/ntsync-iocp'
license=(GPL-2.0-only
         'GPL-2.0-only WITH Linux-syscall-note')
depends=(dkms)
provides=(NTSYNC-MODULE)
conflicts=(salkim-kernel-modules-dkms)
source=()
sha256sums=()

package() {
  local dkms_source="$pkgdir/usr/src/$_module-$pkgver"

  cd "$startdir"
  install -Dm644 Makefile ntsync.c -t "$dkms_source"
  install -Dm644 include/uapi/linux/ntsync.h -t "$dkms_source/include/uapi/linux"
  sed "s/@VERSION@/$pkgver/" dkms.conf.in > "$dkms_source/dkms.conf"

  install -Dm644 LICENSE LICENSES/preferred/GPL-2.0 LICENSES/exceptions/Linux-syscall-note \
    -t "$pkgdir/usr/share/licenses/$pkgname"
  install -Dm644 README.md Documentation/ntsync.rst Documentation/iocp.rst \
    -t "$pkgdir/usr/share/doc/$pkgname"
}
