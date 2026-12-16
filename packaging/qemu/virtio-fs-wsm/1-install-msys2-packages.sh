set -e
pacman -Syu --noconfirm || true
pacman -Syu --noconfirm
pacman -S --needed --noconfirm git curl diffutils make mingw-w64-clang-x86_64-{clang,lld,pkgconf,meson,ninja,cmake,python,glib2,pixman,libslirp,gtk3,libusb,usbredir,gnutls,dtc,spice-protocol,zstd,libva,mesa}
echo SETUP1-DONE
