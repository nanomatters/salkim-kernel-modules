# Salkim kernel modules

Two independently installable DKMS packages provide ntsync with IOCP support
and a modified AMDGPU driver for Linux 7.3.x.

The AMDGPU source starts from upstream Linux 7.3 and carries the driver contained
Salkim VM fixes, sparse mapping optimisations and independent display fixes,
including HDMI FRL enablement, link training and audio fixes.

The driver-contained implementation is synchronized with `kernel-salkim`
`salkim-7.3` at `0606b8cdf614c4cae0d57095896f81cf5ecbbfea`, including the
Linux 7.3.4 AMDGPU fixes and the subsequent AMDGPU backports in that branch.
It uses the same private Salkim capability interface as current bundled RADV
for VA batching, explicit unmaps and relative UserQ priority creation.
Update bundled RADV together with the module to use those extensions.
UserQ scheduling defaults also match that kernel branch, including its
1.25 ms gang quantum. See `amdgpu/SOURCE` for provenance and exclusions.

HDMI VRR/ALLM and passive VRR changes that require modified DRM core are not
included. This module does not preserve every display feature of the full
Salkim kernel driver.

AMDGPU is experimental and currently restricted to 7.3.x kernels with
`CONFIG_DRM_AMDGPU=m`. Keep an unmodified kernel as a boot fallback.

## ntsync

This repository carries the upstream Linux `ntsync` driver as a single
out-of-tree kernel module. It is the development tree for adding kernel-backed
NT I/O completion ports while preserving the existing synchronization API.

## Upstream baseline

- Repository: https://github.com/torvalds/linux.git
- Commit: `1b78070aaef63512688aebfbc82365ef9d6660f1`
- Driver: `drivers/misc/ntsync.c`
- UAPI: `include/uapi/linux/ntsync.h`
- Self-tests: `tools/testing/selftests/drivers/ntsync/ntsync.c`

The imported source, UAPI, documentation, and tests are kept with their
upstream licenses.

## IOCP development

The current development interface provides creation, FIFO posting,
nonblocking and blocking batched removal, absolute timeouts, alert events,
generation based removal abandonment, terminal cancellation, depth queries,
and generic ntsync wait integration. See `Documentation/iocp.rst` for its
semantics and remaining work.

### Experimental overlapped reads

The same `ntsync-iocp-dkms` package can submit overlapped file reads
and signal an event or post to the file's existing completion port.
A matching Wine build checks for read submission and thread-scoped
cancellation at process startup. When both are available, ntsync takes
precedence over `WINE_SIMULATE_ASYNC_READ` and automatic game workarounds.
No launch option is needed.

`CancelIo` waits for the issuing thread's reads on the file to finish,
including reads already marked for cancellation by `CancelIoEx`.
`CancelIoEx` returns without waiting for completion.

Wine keeps its previous read selection with older modules, including
those that can submit reads but cannot wait for cancellation. Set
`WINE_NTSYNC_ASYNC_READ=0` to restore that selection for comparison
on a supported module.

Wine queues eligible reads of every size directly to ntsync. For handles
opened with `FILE_FLAG_NO_BUFFERING`, matching Wine builds request direct
I/O. Reads stay asynchronous when the filesystem or buffer alignment
requires buffered I/O. Synchronous requests, APC callbacks and unsupported
descriptors keep their previous paths.
To verify that the driver accepts reads, look for `inproc_read_file`
with `WINEDEBUG=+sync`. Disable tracing when measuring timing.

## Arch Linux and CachyOS packages

Install the headers for every kernel that should build the module. For the
standard CachyOS kernel:

```sh
sudo pacman -S --needed base-devel linux-cachyos-headers
```

Other kernel variants need their corresponding headers package. Build both
local packages from the repository root with:

```sh
cd package/arch
makepkg -s
```

This produces two packages:

- `ntsync-iocp-dkms`: ntsync with IOCP and optional asynchronous file reads.
- `amdgpu-salkim-dkms`: the modified AMDGPU driver, without ntsync.

Install either generated package by passing its filename to `sudo pacman -U`.
To build and install both together, use `makepkg -si` instead.

Both packages conflict with the old combined `salkim-kernel-modules-dkms`
package. To keep both drivers when migrating, install both new packages in
one transaction. Installing only one removes the old combined package and
its other driver.

DKMS builds ntsync for installed kernels with matching headers and AMDGPU for
supported 7.3.x kernels. Modules are installed under `updates/dkms`.

The AMDGPU package alone manages initramfs updates. After its DKMS
installation, existing mkinitcpio presets are rebuilt if their
images already contain AMDGPU for a 7.3.x kernel. Removal rebuilds those
images again so they use the distribution driver. Other initramfs generators
need their normal manual regeneration procedure.

Confirm the selected modules with:

```sh
modinfo -n ntsync
modinfo -n amdgpu
```

Installation does not replace modules that are already loaded. Reboot after
installing AMDGPU. For ntsync alone, stop all processes using it before reloading:

```sh
sudo modprobe -r ntsync
sudo modprobe ntsync
```

## Build

The running kernel's build tree is used by default:

```sh
make
```

The compiler is selected from the target kernel configuration. Clang-built
kernels use LLVM and GCC-built kernels use GCC. To override the extra Kbuild
arguments explicitly:

```sh
make KBUILD_ARGS=
```

To build against another kernel:

```sh
make KDIR=/path/to/kernel/build
```

The resulting module is `ntsync.ko`. It has the same name as the in-tree
module, so the installed module must be unloaded before loading this one.

Build AMDGPU separately without installing it with:

```sh
make -C amdgpu KDIR=/path/to/kernel/build
```

## Tests

Build the userspace self-tests with:

```sh
make tests
```

Run them against the currently loaded module with:

```sh
make test
```

AMDGPU source regression tests do not submit GPU work and can be run with:

```sh
python3 -m unittest discover -s tests -p 'test_*.py'
```
