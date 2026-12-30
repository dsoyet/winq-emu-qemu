set -eu
export PATH="$(cd dist/m20/ucrt64/bin && pwd):/usr/bin:/ucrt64/bin:/c/Windows/System32"
unset AR LIB INCLUDE
export PIP_CACHE_DIR="$(cygpath -m dist/m20/pip)"
mkdir -p dist/m20/release-build
cd dist/m20/release-build
if ! test -f build.ninja; then
../release-src/configure --prefix=C:/QEMU --cc=gcc --cxx=g++ --target-list=x86_64-softmmu --enable-whpx --with-pkgversion=custom-win32-vulkan.2 --enable-libusb --enable-opengl --enable-virglrenderer --disable-sdl --disable-dbus-display --disable-curses --disable-vnc --enable-slirp --disable-docs --disable-plugins --disable-werror --disable-gtk --enable-tools --disable-guest-agent --disable-tcg --disable-debug-info >configure.log 2>&1 || { tail -20 configure.log; exit 1; }
elif ! grep -qx 'libusb = enabled' meson-private/cmd_line.txt ||
     ! grep -Fqx 'pkgversion = custom-win32-vulkan.2' meson-private/cmd_line.txt; then
    meson configure -Dlibusb=enabled -Dpkgversion=custom-win32-vulkan.2 .
fi
ninja -j12 qemu-system-x86_64.exe qemu-img.exe qemu-io.exe >build.log 2>&1 || { tail -10 build.log; exit 1; }
grep -q '^#define CONFIG_USB_LIBUSB' config-host.h || { echo 'Missing libusb support' >&2; exit 1; }
