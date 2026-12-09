#!/bin/sh
# Builds tiger-touch_<version>_<arch>.deb from a configured and built tree:
#
#   cmake -S pi -B build-pi -G Ninja -DTT_SDL=OFF -DCMAKE_INSTALL_PREFIX=/usr
#   cmake --build build-pi
#   pi/packaging/build-deb.sh build-pi [out-dir]
#
# Built on the architecture it is for (arm64 for the Pi): dpkg-shlibdeps reads
# the program's libraries to write the Depends line.
set -eu
build=$(cd "$1" && pwd)
out=$(cd "${2:-.}" && pwd)
here=$(cd "$(dirname "$0")" && pwd)

version=$(sed -n 's/^TT_VERSION:STRING=//p' "$build/CMakeCache.txt")
prefix=$(sed -n 's/^CMAKE_INSTALL_PREFIX:PATH=//p' "$build/CMakeCache.txt")
[ -n "$version" ] || { echo "no TT_VERSION in $build/CMakeCache.txt" >&2; exit 1; }
[ "$prefix" = /usr ] || { echo "configure with -DCMAKE_INSTALL_PREFIX=/usr (it is $prefix)" >&2; exit 1; }
arch=$(dpkg --print-architecture)

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root="$work/root"
DESTDIR="$root" cmake --install "$build" --component tiger-touch --strip > /dev/null
mkdir -p "$root/DEBIAN" "$root/usr/share/doc/tiger-touch"
install -m 0644 "$here/../../LICENSE" "$root/usr/share/doc/tiger-touch/copyright"
install -m 0755 "$here/debian/postinst" "$here/debian/prerm" "$here/debian/postrm" "$root/DEBIAN/"
(cd "$root" && find etc -type f | sed 's#^#/#') > "$root/DEBIAN/conffiles"

# Libraries, from the program itself. dpkg-shlibdeps wants a debian/control.
mkdir -p "$work/src/debian"
printf 'Source: tiger-touch\n\nPackage: tiger-touch\nArchitecture: any\n' > "$work/src/debian/control"
libs=$(cd "$work/src" && dpkg-shlibdeps -O "$root/usr/bin/tiger-touch" 2> /dev/null | sed -n 's/^shlibs:Depends=//p')
[ -n "$libs" ] || { echo "dpkg-shlibdeps found no libraries" >&2; exit 1; }

size=$(du -sk "$root" | cut -f1)
cat > "$root/DEBIAN/control" << CTRL
Package: tiger-touch
Version: $version
Architecture: $arch
Maintainer: norjms <3048818+norjms@users.noreply.github.com>
Installed-Size: $size
Depends: $libs, adduser, curl, python3, polkitd | policykit-1, pcscd, libccid
Recommends: network-manager
Section: misc
Priority: optional
Homepage: https://github.com/norjms/Tiger-Touch
Description: Tiger Touch printer screen for the Raspberry Pi
 The Tiger Touch firmware, built for Linux: a touch screen that shows and
 controls your 3D printers (Bambu Lab, Klipper, OctoPrint, PrusaLink and more),
 with a USB NFC reader for TigerTag and OpenSpool filament chips.
CTRL

deb="$out/tiger-touch_${version}_${arch}.deb"
dpkg-deb --root-owner-group --build "$root" "$deb" > /dev/null
echo "$deb"
