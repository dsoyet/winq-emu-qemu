"""Package a Core V2.7 UCRT64 build. Run from the Core workspace."""
import bz2
import hashlib
from pathlib import Path
import tarfile
import zipfile

here = Path(__file__).resolve().parent
qemu = here.parents[1]
bios = qemu / "pc-bios"
dist = Path("dist")
ucrt = dist / "m20/ucrt64"
build = dist / "m20/release-build-211"
out = dist / "q-release"
archive = out / "qemu-11.2.0.5-windows-x86_64.zip"

with zipfile.ZipFile(archive, "w", zipfile.ZIP_DEFLATED) as z:
    for name in ("qemu-system-x86_64.exe", "qemu-img.exe", "qemu-io.exe"):
        z.write(build / name, name)
    for name in """libbz2-1 libepoxy-0 libfdt-1 libffi-8 libgcc_s_seh-1 libgio-2.0-0
                   libglib-2.0-0 libgmodule-2.0-0 libgobject-2.0-0 libiconv-2 libintl-8
                   libpcre2-8-0 libpixman-1-0 libslirp-0 libusb-1.0 libwinpthread-1 libz-1 libzstd""".split():
        z.write(ucrt / "bin" / (name + ".dll"), name + ".dll")
    protocol = build / "spice-protocol-0.14.5"
    notice = (protocol / "spice/vd_agent.h").read_text().split("*/", 1)[0]
    z.writestr("licenses/spice-protocol.txt", notice + "*/\n")
    renderer = "libvirglrenderer-1.dll"
    z.write(dist / "v1/native-renderer-build/src" / renderer, renderer)
    z.write(dist / "v1/native-renderer/COPYING", "licenses/virglrenderer.txt")
    for pkg in """libgcc libepoxy libwinpthread vulkan-headers bzip2 dtc libffi glib2
                  libiconv gettext-runtime libslirp libusb pcre2 pixman zlib zstd""".split():
        folder = ucrt / "share/licenses" / pkg
        if not folder.is_dir():
            raise FileNotFoundError(folder)
        for f in sorted(folder.rglob("*")):
            if f.is_file():
                z.write(f, f.relative_to(ucrt / "share"))
    for name in ("LICENSE", "COPYING", "COPYING.LIB"):
        z.write(qemu / name, "licenses/" + name)
    for project, rev in (("seabios", "b52ca86e094d19b58e2304417787e96b940e39c6"),
                         ("ipxe", "4bd064de239dab2426b31c9789a1f4d78087dc63")):
        with tarfile.open(out / "sources" / (rev + ".tar.gz")) as src:
            for member in src:
                p = Path(member.name)
                if len(p.parts) == 2 and p.name.startswith("COPYING"):
                    z.writestr(f"licenses/{project}/{p.name}", src.extractfile(member).read())
    for pattern in ("bios*.bin", "vgabios*.bin", "linuxboot_dma.bin", "multiboot_dma.bin",
                    "pvh.bin", "kvmvapic.bin", "efi-*.rom", "pxe-*.rom", "edk2-licenses.txt"):
        for f in sorted(bios.glob(pattern)):
            z.write(f, "share/" + f.name)
    for name in ("edk2-x86_64-code.fd", "edk2-x86_64-secure-code.fd"):
        z.writestr("share/" + name, bz2.decompress((bios / (name + ".bz2")).read_bytes()))
    z.write(here / "README.md", "README.md")

digest = hashlib.sha256(archive.read_bytes()).hexdigest()
archive.with_suffix(".zip.sha256").write_text(f"{digest}  {archive.name}\n", newline="\n")
print(digest, archive)
