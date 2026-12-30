set -eu
cd "$(cygpath -u "$(pwd -W)")"
export PATH="$(cd dist/m20/ucrt64/bin && pwd):/usr/bin:/ucrt64/bin:/c/Windows/System32"
unset AR LIB INCLUDE
export PIP_CACHE_DIR="$(cygpath -m dist/m20/pip)"
mkdir -p dist/m20/release-build-211
cd dist/m20/release-build-211

# qemu-vdagent needs only these protocol headers. Keep them build-local.
protocol=spice-protocol-0.14.5
if ! test -f "$protocol.tar.xz"; then
    curl -fsSL "https://www.spice-space.org/download/releases/$protocol.tar.xz" -o "$protocol.tar.xz"
fi
echo "baf58449f6e89d19f475899ad5fb9196fdc46c03cc53233f4e39cf2978f9cff7  $protocol.tar.xz" | sha256sum -c -
tar -xf "$protocol.tar.xz"
cat > spice-protocol.pc <<EOF
Name: spice-protocol
Description: SPICE protocol headers
Version: 0.14.5
Cflags: -I"\${pcfiledir}/$protocol"
EOF
export PKG_CONFIG_PATH="$(pwd -W)${PKG_CONFIG_PATH:+;$PKG_CONFIG_PATH}"

if ! test -f build.ninja; then
../release-src/configure --prefix=C:/QEMU --cc=gcc --cxx=g++ --target-list=x86_64-softmmu --enable-whpx --with-pkgversion=custom-win32-vulkan.8 --enable-libusb --enable-spice-protocol --disable-spice --enable-opengl --enable-virglrenderer --disable-sdl --disable-dbus-display --disable-curses --disable-vnc --enable-slirp --disable-docs --disable-plugins --disable-werror --disable-gtk --enable-tools --disable-guest-agent --disable-tcg --disable-debug-info >configure.log 2>&1 || { tail -20 configure.log; exit 1; }
elif ! grep -qx 'libusb = enabled' meson-private/cmd_line.txt ||
     ! grep -qx 'spice_protocol = enabled' meson-private/cmd_line.txt ||
     ! grep -Fqx 'pkgversion = custom-win32-vulkan.8' meson-private/cmd_line.txt; then
    meson configure -Dlibusb=enabled -Dspice_protocol=enabled -Dspice=disabled -Dpkgversion=custom-win32-vulkan.8 .
fi
ninja -j12 qemu-system-x86_64.exe qemu-img.exe qemu-io.exe >build.log 2>&1 || { tail -10 build.log; exit 1; }
grep -q '^#define CONFIG_USB_LIBUSB' config-host.h || { echo 'Missing libusb support' >&2; exit 1; }
grep -qx '#define CONFIG_SPICE_PROTOCOL' config-host.h || { echo 'Missing qemu-vdagent support' >&2; exit 1; }
