# Maintainer: MrOz59 <https://github.com/MrOz59>
#
# DKMS package for the Hermes-KMS virtual display driver. DKMS rebuilds the
# module automatically for every installed kernel, the same way evdi-dkms does.
#
# This is a -git PKGBUILD: it builds from the latest commit on the default
# branch. Once tagged releases exist, a versioned PKGBUILD can pin a tag.

pkgname=(hermes-kms-dkms-git hermes-kms-seatd-git hermes-kms-compositor-git)
pkgbase=hermes-kms-git
_pkgbase=hermes-kms
pkgver=0.4.1
pkgrel=1
pkgdesc="Hermes-KMS zero-copy virtual display DRM/KMS driver (DKMS)"
# x86_64 for the compositor package; the DKMS source and seat broker are 'any'.
arch=('x86_64')
url="https://github.com/Open-Pantheon/Hermes-KMS"
license=('GPL2' 'MIT')
makedepends=('git' 'libdrm' 'mesa' 'pkgconf')
source=("git+https://github.com/Open-Pantheon/Hermes-KMS.git")
sha256sums=('SKIP')

pkgver() {
  cd "$srcdir/Hermes-KMS"
  # <driver-version>.r<commits>.g<short-sha> — sortable and unique per commit.
  local _ver
  _ver=$(awk '
    /^#define HERMES_KMS_DRIVER_MAJOR/ { maj=$3 }
    /^#define HERMES_KMS_DRIVER_MINOR/ { min=$3 }
    /^#define HERMES_KMS_DRIVER_PATCH/ { pat=$3 }
    END { print maj"."min"."pat }' kernel/hermes-kms/hermes_kms.c)
  printf '%s.r%s.g%s' "$_ver" \
    "$(git rev-list --count HEAD)" \
    "$(git rev-parse --short HEAD)"
}

build() {
  cd "$srcdir/Hermes-KMS"
  # Only the compositor package has compiled userspace; the module is built by DKMS.
  make gpu-pair
}

check() {
  cd "$srcdir/Hermes-KMS"
  make check-gpu-pair check-kwin-helper
}

package_hermes-kms-dkms-git() {
  cd "$srcdir/Hermes-KMS"

  pkgdesc="Reusable virtual display DRM/KMS driver and public UAPI (DKMS)"
  arch=('any')
  depends=('dkms' 'acl')
  provides=('hermes-kms')
  conflicts=('hermes-kms')
  install="${_pkgbase}-core.install"

  local _dest="$pkgdir/usr/src/${_pkgbase}-${pkgver}"
  install -dm755 "$_dest"

  # DKMS needs only the module build files. Do not copy generated/host-native
  # tool binaries or unrelated packaging assets into the privileged source tree.
  cp -a Makefile dkms.conf include kernel "$_dest/"

  # Make the DKMS package version match the directory DKMS expects.
  sed -i "s/^PACKAGE_VERSION=.*/PACKAGE_VERSION=\"${pkgver}\"/" "$_dest/dkms.conf"

  # Keep package and image-based installs on the same runtime manifest.
  make DESTDIR="$pkgdir" \
    HERMES_LICENSE_DIR="/usr/share/licenses/$pkgname" \
    install-core-configs install-uapi
}

package_hermes-kms-seatd-git() {
  cd "$srcdir/Hermes-KMS"

  pkgdesc="Optional private seat broker for Hermes-KMS virtual displays"
  arch=('any')
  depends=('hermes-kms-dkms-git' 'seatd')
  optdepends=('polkit: authorize hermes-kms-setup through pkexec')
  install="${_pkgbase}.install"
  make DESTDIR="$pkgdir" install-broker-configs
}

package_hermes-kms-compositor-git() {
  cd "$srcdir/Hermes-KMS"

  pkgdesc="KWin support for Hermes-KMS virtual displays: GPU rendering, 10-bit and HDR without a CPU copy"
  depends=('hermes-kms-dkms-git' 'libdrm' 'mesa')
  optdepends=('kwin: hermes-kms-kwin starts it on a Hermes-KMS card')
  make DESTDIR="$pkgdir" install-compositor
}
