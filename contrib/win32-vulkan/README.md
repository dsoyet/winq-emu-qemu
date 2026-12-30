# QEMU 11.2.0.8 for Windows x86_64

Custom Win32 Vulkan distribution based on upstream QEMU v11.2.0
(88504569ca0b866453260fbc01f7990bbbf40b47), Core V2.7 fork a1c87498d,
and virglrenderer 1.3.0 (9a317a2718181d46a54cbb5544f87d5b1a2ec184).
Packaging revision 8. Independent of the official Windows distribution.

Install with `scoop install dev/qemu -g` or extract the entire ZIP into one
directory. Keep share and DLLs beside the executables. Requires Windows x64
with Windows Hypervisor Platform, Media Foundation, and a vendor GPU driver
with Vulkan and OpenGL for graphical use. The system supplies vulkan-1.dll.

Run `qemu-system-x86_64 -readconfig vm.cfg -display win32-vulkan`.
Interactive desktop sessions default to win32-vulkan. Replace SDL or GTK
display options and remove their backend-specific arguments. Use
`-display none` or `-nographic` for unattended use. SSH sessions identified
by SSH_CONNECTION or SSH_CLIENT and invisible window stations skip the
Vulkan default. There is no automatic fallback on graphics initialization errors.

Includes WHPX, host CPU, Q35, VirtIO disk and networking, user networking,
VirGL, Venus, DirectSound (ich9-intel-hda and hda-output), QMP, HMP and serial.
Use `-accel whpx -cpu host`. The share directory contains SeaBIOS, VGA BIOS,
network and boot ROMs, EDK2 x86_64 code and Secure Boot capable code.
Use a primary graphics device with Vulkan. For a VM without a graphics device,
select `-display none`. For UEFI, pass the actual pflash file path, for example
`-drive "if=pflash,format=raw,readonly=on,file=$((Get-Command qemu-system-x86_64.exe).Source | Split-Path)\share\edk2-x86_64-code.fd"`
in PowerShell. Supply a compatible per-VM variable store as needed.
No enrolled keys or private variable store included.
Secure Boot requires separate guest configuration.

Only qemu-system-x86_64, qemu-img and qemu-io are shipped. No other targets,
TCG, SDL, GTK, VNC, SPICE server or viewer, QXL, usbredir, curses, D-Bus display, plugins, guest agent, qemu-edid,
qemu-nbd or qemu-storage-daemon. Existing synchronous scanout constraints
apply. A producer must complete its writes before FLUSH.

## Optional text clipboard

Append these sections to the configuration of a trusted VM only.
The interactive win32-vulkan backend starts the native clipboard peer
after the guest negotiates clipboard support. The default is off. While
enabled, both sides can read copied text, including the current host text.
Only Unicode plain text is shared. The guest clients accept up to 1 MiB
minus 28 bytes. No SPICE server, graphics driver or viewer is required.
Leave mouse off to preserve the guest's pointing device.

```ini
[device "virtio-serial"]
  driver = "virtio-serial-pci"

[chardev "vdagent"]
  backend = "qemu-vdagent"
  clipboard = "on"
  mouse = "off"

[device "vdagent-port"]
  driver = "virtserialport"
  chardev = "vdagent"
  name = "com.redhat.spice.0"
```

Install [clip-win](https://github.com/dsoyet/core/tree/v26-v27/guest/clip-win)
in the Windows guest, or use the optional M8 clipboard component in the
[Buildroot fork](https://github.com/dsoyet/buildroot). Both use the virtio
serial port. Host and guest applications may retain clipboard history.

## Native desktop controls in 11.2.0.8

For a desktop VM, append the following devices to its configuration.
If an xHCI controller already exists, use its bus for the tablet.

```ini
[device "xhci"]
  driver = "qemu-xhci"

[device "tablet"]
  driver = "usb-tablet"
  bus = "xhci.0"
```

Windows Server 2025 uses its built-in xHCI and HID drivers. No physical
USB device or additional host driver is required. Keep the clipboard
channel's `mouse` setting off. No devices are added to existing VMs
automatically.

* With the tablet active, move in and out freely. In .8, hovering over
  the visible image updates the guest pointer even before the window
  has keyboard focus. The first click goes to the guest. Dragging holds
  mouse capture only until the last button is released.
* Omit the two sections for PS/2 relative input, including applications
  that need continuous relative motion. With both devices present, use
  `info mice` and `mouse_set INDEX` in the QEMU monitor to switch.
* With the default relative mouse, click the image once to grab it. The
  first click stays on the host. The first movement reveals the actual
  guest cursor, which can still be near an edge. Subsequent clicks go
  to that position. Guest acceleration still applies.
* In a window, continue moving past an edge reported by the guest cursor
  to release. Move back inside the focused image to recapture. Use
  `-display win32-vulkan,auto-recapture=off` for click-only recapture or
  `-display win32-vulkan,seamless=off` for traditional capture. Fullscreen,
  button drags and guests without cursor feedback retain capture. Use
  Ctrl+Alt for manual release.
* Absolute devices map directly to the image, excluding black bars. The
  backend follows QEMU's active mouse, supports five buttons and both wheel
  axes, and uses the guest cursor shape and hotspot when supplied. For a
  software cursor the guest draws the pointer.
* Alt+Enter toggles fullscreen. Alt+Tab switches host applications.
  Ctrl+Alt+End sends Ctrl+Alt+Delete to the guest. Focus loss, minimize
  and pause release capture. Click again to grab after returning.
* Closing the window sends a power button request. If the guest ignores
  it, shut down from inside the guest or use the monitor.

## Window resizing

* `-display win32-vulkan,resize=guest` is the default. When the visible
  guest resolution changes, the window fits the image at one physical
  pixel per guest pixel, scaling down as needed to fit the monitor's work
  area. Manual sizing lasts until the next resolution change. If the
  window is maximized, minimized or fullscreen, it adjusts on restore.
  The guest receives no window size requests.
* `-display win32-vulkan,resize=host` sends the client size in physical
  pixels to the guest via QemuUIInfo. The guest driver can keep its
  current resolution. Guest resolution changes leave the window size alone.
* `-display win32-vulkan,resize=fixed` disables automatic resizing in
  both directions. You can still resize the window manually.

All modes preserve the image aspect ratio and use the same image bounds
for display and input. You can combine `resize` with `seamless` and
`auto-recapture`.

## Changes in 11.2.0.3

Venus reports the CPU-visible BAR on discrete NVIDIA GPUs as device-local
only when a coherent system-memory alternative exists. This avoids failed
NT-backed allocations and missing Blob objects seen with Venera 0.2.5.193
on Windows Server 2025. Use `-d guest_errors` for the failing stage, return
code and Blob fields. Set `VIRGL_LOG_LEVEL=info` for Vulkan allocation details.

Repeated `hostfwd` entries in a `[netdev]` section now all take effect.
Review existing rules before upgrading and use explicit loopback addresses
for local services.

## USB passthrough

This build includes QEMU's libusb-backed usb-host device. Upgrade a global
dev/qemu installation with `scoop update qemu -g`. Close running VMs first.
Use `qemu-system-x86_64 -device usb-host,help` for the supported properties.
The HMP command `info usbhost` lists host devices without attaching them.
To pass a selected device to a guest, use an xHCI controller and specify
its current bus and address, for example:

```text
-device qemu-xhci,id=xhci -device usb-host,bus=xhci.0,hostbus=BUS,hostaddr=ADDR
```

Replace BUS and ADDR with the numbers for the intended device. Passing a
device to the guest can interrupt its use on the host. Enumeration alone
does not establish that the Windows driver permits a claim. No drivers are
installed or changed by this package. Android mode changes may change the
device address or product ID. Physical Android testing is pending.

## Sources and rebuilding

[Release and source archives](https://github.com/dsoyet/winq-emu-qemu/releases/tag/v11.2.0-win32-vulkan.8).
QEMU is GPL-2.0-only as a whole. See licenses for QEMU, virglrenderer,
SeaBIOS, iPXE and DLL terms, and share/edk2-licenses.txt for EDK2.
SeaBIOS supplies the VGA images. QEMU pc-bios/optionrom supplies the boot
helpers. Firmware build rules are in roms and pc-bios. MSYS2 source packages
include the distribution recipes. GCC runtime exception applies to libgcc.

Use the Core V2.7 workspace layout on Windows with MSYS2 bash, uv and Task.
Extract the UCRT64 packages listed in contrib/win32-vulkan/toolchain.sha256
from https://repo.msys2.org/mingw/ucrt64/ into dist/m20 (preserve ucrt64).
Put the tagged QEMU tree at dist/m20/release-src, keycodemapdb f5772a62ec52591ff6870b7e8ef32482371f22c6
in its subprojects/keycodemapdb and the renderer tree at dist/v1/native-renderer.
Extract the companion dependency archive into dist/q-release/sources.
Put spice-protocol-0.14.5.tar.xz from that archive in dist/m20/release-build-211
to build offline. Otherwise build.sh downloads and verifies these headers.
The existing QEMU core still uses GLib. The clipboard adds no runtime DLL.
The toolchain lock includes mingw-w64-ucrt-x86_64-libusb 1.0.30-1.
Check the package SHA-256 against toolchain.sha256 before extraction.
For a revision 1 workspace, add just that UCRT64 package and rerun the
package task with the existing renderer. Fresh builds use --enable-libusb.
Cached builds set the equivalent Meson option and check CONFIG_USB_LIBUSB.
The companion archive contains mingw-w64-libusb-1.0.30-1.src.tar.zst
(LGPL-2.1, see licenses/libusb/COPYING).
Use LF line endings for shell scripts. From the workspace root in PowerShell:

```powershell
$u = "$pwd/dist/m20/ucrt64"
$env:PATH = "$u/bin;$env:PATH"
$env:CC = "gcc"
$env:PKG_CONFIG_PATH = "$u/lib/pkgconfig"
$env:PYTHONDONTWRITEBYTECODE = "1"
meson setup --prefix "$u" dist/v1/native-renderer-build dist/v1/native-renderer -Dvenus=true -Dvideo=true -Dtests=false -Dcheck-gl-errors=true
ninja -C dist/v1/native-renderer-build
meson install -C dist/v1/native-renderer-build --no-rebuild
task -t dist/m20/release-src/contrib/win32-vulkan/Taskfile.yml package
```

Start with an empty release-build-211 when changing configure options. The complete
configure command is in build.sh. Output goes to dist/q-release. Build paths,
timestamps and ZIP metadata may affect hashes.
