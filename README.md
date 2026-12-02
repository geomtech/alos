# ALOS - Alexy Operating System

ALOS is a minimalist x86-64 operating system kernel written in C and x86-64 Assembly, designed for learning and active experimentation. It boots through Limine and runs on QEMU or VirtualBox. It implements core OS concepts including memory management, privilege separation, multitasking, storage, filesystem support, a TCP/IP networking stack, and a graphical user interface.

> **Note:** Code comments in this project are written in **French**. The codebase serves as both a learning resource and a functional kernel.

## Current development focus

The current priority is to keep the x86-64 scheduler, Ring 0/Ring 3 transitions, TSS handling, and `iretq` context restoration regression-free while developing the native runtime and multiprocess desktop.

`fork`, `execve`, `waitpid`, sparse demand-paged `mmap`, static ELF TLS, SIMD context preservation and basic pthread support are implemented. Automated QEMU regression scripts exercise these features on actual ALOS executables.

Next major milestones:
1. Continue the Chromium/C++ runtime bootstrap and upstream build integration
2. Complete missing POSIX services: signals, active socket APIs and broader event multiplexing
3. Harden asymmetric SMP and Copy-on-Write under concurrent workloads
4. AHCI/SATA DMA, then NVMe

An experimental Chromium 140.0.7339.80 `content_shell` displays Google on the ALOS desktop in QEMU. It uses a single-process renderer, software graphics and no sandbox; it is not a complete or production-ready browser port. Base, Mojo and native runtime smoke tests cover only selected features. See [the detailed port status](docs/chromium-port.md) for observed results and limitations.

## Features implemented and future plans

The opt-in `-MojoBindings` bootstrap now also generates, builds and executes a typed C++ Mojo `Remote`/`Receiver` request/reply across parent and child processes, with a transferred shared-buffer handle. This targeted smoke passes on ALOS under both QEMU `qemu64` and `max`; it does not establish general Mojo bindings or browser support.

### Core System ✓
- [x] GDT/IDT setup
- [x] Physical Memory Manager
- [x] Kernel Heap
- [x] Virtual Memory (Paging) and separate user process address spaces
- [x] RTC Real-Time Clock
- [x] PIT Programmable Interval Timer
- [x] Kernel Logging System (file-based, /system/logs)
- [x] System logs
- [ ] ACPI Support (power management, shutdown/reboot)
- [x] Experimental asymmetric SMP: parallel user threads, kernel services serialized on the BSP
- [x] Local APIC/x2APIC for SMP (no IOAPIC)
- [ ] Kernel modules loading (dynamic drivers)

### Memory Management
- [x] Per-process page tables and VM region management
- [x] Sparse demand paging for mmap regions
- [x] mincore residency queries and managed-RAM/free-memory reporting
- [x] Copy-on-Write (COW) for private forked pages
- [x] Anonymous mmap and private file mappings
- [x] mmap protections, munmap and private MADV_DONTNEED
- [x] Shared memory objects and shared anonymous mappings
- [x] Shared mappings of ordinary Ext4 files (per-inode page cache, msync/munmap/exit writeback)
- [ ] Swap support

### Process & Scheduling
- [x] Multitasking (Round Robin scheduler)
- [x] x86-64 Context Switching (kernel and user threads)
- [x] User Space (Ring 3) with TSS
- [x] Ring 0/Ring 3 `iretq` context restoration
- [x] System Calls (POSIX/BSD-like interface)
- [x] Priority-based scheduler
- [ ] Process groups and sessions
- [x] Fork, execve and waitpid (with current ALOS limitations)
- [x] Static ELF TLS and per-thread FS base
- [x] x87/SSE/AVX context preservation (FXSAVE or XSAVE)
- [ ] Signals (POSIX-like)
- [ ] Real-time scheduling (SCHED_FIFO, SCHED_RR)

### IPC (Inter-Process Communication)
- [x] Anonymous pipes with blocking waits (named/FIFO not implemented)
- [ ] Message queues
- [ ] Semaphores
- [x] Native named IPC channels with blocking waits
- [x] Shared memory objects and controlled SHM descriptor transfer
- [ ] Unix domain sockets

### Storage & File Systems
- [x] PCI Enumeration
- [x] ATA/IDE driver (bus-master DMA with PIO fallback)
- [x] VFS Layer
- [x] Ext4 root filesystem (extents, 64bit, flex_bg, metadata_csum, htree, xattrs)
- [x] Ordered-mode JBD2 journal with replay, orphan list, periodic commit
- [x] Ext2/Ext3 volumes, symlink following, hard links, atomic rename
- [x] File/Directory Creation (vfs_create, vfs_mkdir)
- [ ] AHCI/SATA driver (DMA support)
- [ ] NVMe driver
- [ ] FAT32 support
- [ ] ISO9660 (CD-ROM filesystem)
- [x] Advisory record locks and flock for regular files
- [ ] Inotify/fsnotify (file change notifications)
- [ ] RAID support (software)

### Network Stack
- [x] Ethernet/ARP
- [x] IPv4/ICMP
- [x] UDP/DHCP
- [x] DNS Resolver (A, PTR, CNAME + cache)
- [x] Ping with DNS support
- [x] TCP Implementation (full state machine)
- [x] Simple HTTP server based on storage
- [ ] IPv6 support
- [ ] Network bridging/routing
- [ ] Firewall/packet filtering (iptables-like)
- [ ] Raw sockets
- [ ] Unix domain sockets
- [ ] TLS/SSL
- [ ] SSH server/client
- [ ] FTP/SFTP
- [ ] NFS client

### Device Drivers
- [x] VGA Console
- [x] PS/2 Keyboard
- [x] Azerty keyboard (with keymap abstraction)
- [ ] USB stack (XHCI/EHCI/UHCI)
- [ ] USB HID (keyboard/mouse)
- [ ] USB Mass Storage
- [ ] Audio driver (AC97/Intel HDA)
- [x] Ethernet driver Intel I219-V
- [ ] WiFi support (with WPA2/WPA3)
- [ ] Graphics card drivers (Intel/AMD/NVIDIA)
- [ ] Serial port (COM1-4) advanced support
- [ ] Parallel port support

### User Interface
- [x] Interactive Shell with history
- [x] Persistent history (`/config/history`)
- [x] Multiprocess userland desktop + mouse
- [x] Window manager/compositor with independent ELF applications
- [ ] OpenGL support
- [x] Framebuffer console (VESA/GOP)
- [ ] UTF-8 string and console
- [x] Font rendering (TrueType/FreeType)
- [x] Damage-based compositor rendering and GUI event-loop optimizations
- [x] Basic GUI component/widget framework
- [x] Desktop environment (launcher, taskbar, maximize/minimize, split screen)
- [ ] Advanced widget toolkit (layout, theming, richer controls)
- [ ] Multi-monitor support

### User Space & Applications
- [x] Static ELF64 loading
- [ ] Dynamic linking (shared libraries .so)
- [x] Native libc subset with thread-local errno
- [x] Basic pthread create/join/detach, mutexes, condition variables, reader/writer locks, once and keys
- [x] C/C++ constructors, global/TLS destructors and static TLS runtime
- [x] Target libc++/libc++abi bootstrap (limited profile)
- [ ] Math library (libm)
- [ ] Compression libraries (zlib, gzip)
- [x] Basic utilities (sh, ls, cat, mkdir, touch, rm, rmdir, ps, ping, wget, etc.)
- [ ] Broader POSIX utility coverage (cp, mv, grep, etc.)
- [ ] Text editor (vi/nano-like)
- [ ] Package manager
- [ ] GCC/Compiler toolchain port

### Configuration & Scripts
- [x] Scripting files (`/config/startup.sh`)
- [x] Network configuration files (`/config/network.conf`)
- [x] Persistent history (`/config/history`)
- [ ] Init system (systemd/OpenRC-like)
- [ ] Service management
- [x] Process environment with exec inheritance and libc mutation APIs
- [ ] User authentication (/etc/passwd, /etc/shadow)
- [ ] Permissions and ACL
- [ ] Cron/scheduled tasks

### Security
- [ ] User/group management
- [ ] File permissions (chmod/chown)
- [ ] Access Control Lists (ACL)
- [ ] Sandboxing/containers
- [ ] Secure boot support
- [ ] ASLR (Address Space Layout Randomization)
- [x] RW/NX protections for mmap regions; RWX mappings rejected
- [ ] Complete executable-memory protection policy across ELF/heap mappings
- [x] Host-backed getentropy via legacy VirtIO RNG (trusted deployment required)
- [ ] Encrypted filesystems
- [ ] SELinux/AppArmor-like MAC

### Development & Debugging
- [x] QEMU remote GDB workflow (`make debug`)
- [x] Serial logging and live log viewer (`serial.log`, `logs.ps1`, `run-debug.ps1`)
- [ ] Kernel debugger (kdb)
- [ ] System call tracing (strace-like)
- [ ] Performance profiling tools
- [ ] Memory leak detection
- [ ] Code coverage tools

### Advanced Features
- [ ] Virtualization support (KVM guest)
- [ ] Containers/namespaces
- [ ] Control groups (cgroups)
- [ ] Hibernation support
- [ ] Laptop features (battery, backlight)
- [ ] Bluetooth stack
- [ ] TPM support
- [ ] Hot-plug devices support

### Documentation & Testing
- [x] GUI client API documentation
- [ ] User manual
- [x] Automated native QEMU VM/runtime regression suites
- [ ] Continuous integration
- [ ] Benchmarking suite

## Current limitations

ALOS remains an educational OS, not a production-secure or fully POSIX-compatible system:

- Fork shares private resident pages using COW and duplicates only the calling thread of a multithreaded process. Waitpid returns the raw ALOS status.
- Demand paging and mprotect apply to managed mmap regions; mprotect does not yet cover ELF segments or the brk heap. Swap is not implemented.
- Shared file mappings use a non-evicting per-inode page cache (64 MiB per object, 16384 pages total); msync and fsync write pages dirtied by processes mapping the file. Shared anonymous/SHM backing is currently eager and limited to 16 MiB per object, and rejects MADV_DONTNEED.
- Ring 3 threads can run in parallel on secondary CPUs, but kernel services and historical cooperative Ring 0 sections remain serialized on the BSP. This is not a fully reentrant SMP kernel; see [SMP details](docs/SMP.md).
- TLS is static only. Reader/writer locks allow concurrent readers and exclusive writers with blocking waits, reader preference and no FIFO guarantee; rwlock attributes, timed locks and process-shared operation are unsupported. Pthread creation supports stack-size/detach attributes and native stack queries, but not caller-supplied stacks or the full attribute API. Cancellation and barriers remain incomplete.
- CLOCK_BOOTTIME, CLOCK_MONOTONIC_RAW and CLOCK_MONOTONIC_COARSE currently share millisecond-resolution monotonic kernel uptime: suspend/resume and NTP adjustment are not implemented. CLOCK_THREAD_CPUTIME_ID measures the current thread's PIT-accounted CPU time, not uptime; CLOCK_REALTIME_COARSE uses real wall time at millisecond resolution. gettimeofday returns realtime and, when requested, zero UTC timezone fields. Calendar APIs, including localtime and mktime, support UTC only, not configurable local timezones.
- The libc has sscanf/vsscanf, getc/putc and one-byte ungetc pushback, plus limited C/POSIX/UTF-8 locale APIs; these additions do not establish full POSIX stdio or locale compliance.
- Wide formatting and UTF-8 wide stream I/O support console and writable file descriptors, without general stream orientation/fwide. Native FD/metadata APIs, file creation/sync, pread/pwrite, ftruncate, fopen/fdopen and fseek/ftell are implemented. VFS offsets remain limited to 32 bits. POSIX fcntl record locks and flock are implemented as advisory locks on regular files (no OFD locks or lockf); path-at APIs and full permission enforcement remain unsupported. Pending wide pushback makes ftell/SEEK_CUR unsupported.
- Passive IPv4 sockets and poll have native coverage. Unnamed AF_UNIX stream pairs, SCM_RIGHTS descriptor passing and poll integration are implemented and exercised by native tests. A native active-connect SYN path exists; the socket/network fleet now passes under qemu64 and max, while retransmission/timeout behavior remains limited. getaddrinfo has a serialized kernel-backed IPv4 DNS A-record path with a bounded wait and one ARP-oriented retry, and its live-DNS regression passes under qemu64. Named Unix sockets, peer credentials, IPv6 and full socket-option support remain absent. Anonymous pipes return EPIPE without SIGPIPE; access supports only F_OK.
- The original named ALOS IPC remains distinct from Unix sockets. Mojo/ipcz now has a focused parent/child smoke over the Unix-socket/SCM_RIGHTS path, but general Mojo coverage and browser process integration are not established. Full POSIX signal and event-wait coverage remain incomplete.
- Authentication, file permissions, sandboxing, ASLR and cryptographic entropy are not complete. Older libc wrappers do not all use uniform POSIX errno conventions.
- getentropy fails closed without a configured trusted VirtIO RNG. Native source/concurrency tests are not cryptographic health tests or proof of host binary authenticity; temporary names use PID/counters, not cryptographic randomness.

## Project Structure

```
src/
├── arch/x86_64/       # GDT/IDT/TSS, interrupts, context switching, CPU and xstate
├── config/            # Kernel configuration
├── kernel/            # Boot, scheduling, syscalls, ELF, TLS, futex, IPC, SHM and display
├── mm/                # PMM, heap, VMM and per-process VM regions
├── drivers/           # Hardware drivers
│   ├── ata.c/h        # ATA/IDE disk driver
│   ├── pci.c/h        # PCI bus driver
│   ├── virtio/        # VirtIO transport/device support
│   └── net/           # PCnet, VirtIO-net and Intel E1000E drivers
├── fs/                # Filesystems
│   ├── vfs.c/h        # Virtual File System layer
│   ├── ext2.c/h       # Ext2/3/4 driver (VFS glue, mount, operations)
│   └── ext4_*.c       # Metadata, extents, directories, JBD2 journal, CRC
├── net/               # Network stack
│   ├── core/          # Network infrastructure
│   ├── l2/            # Layer 2 (Ethernet, ARP)
│   ├── l3/            # Layer 3 (IPv4, ICMP, Routing)
│   └── l4/            # Layer 4 (UDP, TCP, DHCP, DNS)
├── shell/             # Kernel command interpreter
│   ├── shell.c/h      # Shell core (readline, history, parsing)
│   └── commands.c/h   # Built-in commands (help, ping, exec, etc.)
├── userland/
│   ├── cmd/           # Installed shell and utilities
│   ├── libc/          # Native libc, CRT and syscall wrappers
│   ├── desktop/       # Official desktop, window manager and compositor
│   ├── libgui/        # Client GUI library
│   ├── gui/           # Shared rendering helpers, fonts and FreeType
│   └── *-test.c/cc    # Native regression programs
└── include/           # Shared kernel headers, Limine and ELF definitions

disk_structure/        # Filesystem template and application manifests
ports/chromium/        # Runtime build environment, scripts, patches and licenses
docs/                  # GUI/API, drivers, MMIO and Chromium port documentation
```

## Architecture Overview

The official GUI is a userland display server: `/bin/gui` is built from `src/userland/desktop/`. Independent ELF applications use `libgui.a`, native IPC and shared ARGB surfaces. Only the display owner accesses the framebuffer and hardware input.

The launcher reads `/share/applications/*.desktop` manifests. The browser
entry launches Chromium `content_shell` directly. See [desktop architecture](docs/GUI.md) and [the client API](docs/GUI-API.md) for application integration.

```
┌─────────────────────────────────────────────────────────┐
│              User Space (Ring 3)                        │
│       Desktop + apps  │  Shell  │  libc / libgui          │
├─────────────────────────────────────────────────────────┤
│                  System Calls (int 0x80)                │
├─────────────────────────────────────────────────────────┤
│              Kernel Space (Ring 0)                      │
├─────────────────────────────────────────────────────────┤
│       VFS / VM / IPC / SHM / Display / Network APIs       │
│  (open, read, readdir)   │    (send, recv, socket)      │
├──────────────────────────┼──────────────────────────────┤
│   Ext4   │  (Future FS)  │  TCP/UDP  │ ICMP │ DHCP/DNS  │
├──────────────────────────┼──────────────────────────────┤
│      ATA Driver          │     IPv4  │  ARP  │ Ethernet │
├──────────────────────────┼──────────────────────────────┤
│      IDE Controller      │  VirtIO / PCnet / E1000E      │
├──────────────────────────┴──────────────────────────────┤
│                    PCI Bus                              │
├─────────────────────────────────────────────────────────┤
│             Hardware / VM (x86-64)                     │
└─────────────────────────────────────────────────────────┘
```

## Building

### Prerequisites

- Windows workflow: PowerShell, Docker Desktop (Linux containers), QEMU and its bundled EDK2 firmware
- Compiler: `x86_64-elf-gcc` / `x86_64-elf-ld` when available (the Makefile can fall back to the native GCC toolchain)
- Assembler: `nasm`
- ISO tooling: `xorriso`
- Disk utilities: `e2fsprogs` (`mkfs.ext4`, `debugfs`, `e2fsck`)
- Emulator: `qemu-system-x86_64` and/or VirtualBox
- Bootloader: Limine v10.x (downloaded/built automatically by the Makefile)
- Runtime/C++ builds: Clang and related tools supplied by the runtime Docker image

### Windows quick start

Run from the repository root:

```powershell
docker build -t alos-runtime -f ports\chromium\build\Dockerfile.runtime .
.\run.ps1 build          # Build kernel, userland, disk and ISO via Docker
.\run.ps1 run            # Run existing images in QEMU
.\run.ps1 debug          # Rebuild, then start paused for GDB on port 1234
Get-Content .\serial.log -Wait
```

`run.ps1` expects QEMU under `C:\Program Files\qemu` and uses the bundled `share\edk2-x86_64-code.fd` firmware. Adjust these paths in the script for a different installation. No native Windows cross-toolchain is required with Docker.

> **Disk data warning:** `make disk.img`, `make iso` and `run.ps1 build` recreate the 512 MiB `disk.img` from the template and built applications. Back up guest data before rebuilding. The regression runner below creates a separate test disk instead.

### Linux / Docker compilation

```bash
# Build the kernel
make

# Clean build artifacts
make clean

# Full rebuild
make clean && make
```

### Creating the Ext4 Disk Image

The disk image is generated from `disk_structure/` plus the built userland binaries:

```bash
make disk.img
```

The current Makefile creates a 512 MiB Ext4 image (`mkfs.ext4` defaults, see
`docs/ext4.md`) and stages user applications
under `/bin`. To include Chromium, provide its `out/alos-blink` directory in a
build-environment path:

```bash
make fs_root CHROMIUM_RUNTIME_DIR=/path/to/out/alos-blink
make disk.img
```

This strips and installs `content_shell`, `content_shell.pak`, `icudtl.dat`
and the available V8 snapshots. Without `CHROMIUM_RUNTIME_DIR`, the Chromium
launcher entry and runtime are omitted so no broken launcher is staged.

### Running

```bash
make                     # Build the x86-64 kernel (alos.elf)
make iso                 # Build the bootable Limine ISO
make run                 # Run in VirtualBox (default target)
make run-qemu            # Run in QEMU with UEFI
make run-qemu-fast       # QEMU + KVM + accelerated VirtIO VGA/OpenGL
make run-qemu-fast-no-kvm # Accelerated display without KVM
make debug               # Start QEMU paused with a GDB server on :1234
make clean               # Remove build artifacts
make distclean           # Also remove Limine
```

`make run-qemu` currently invokes `qemu-system-amd64` and uses firmware paths under `/usr/share/OVMF/`; ensure the executable and firmware exist on your distribution. Fast targets configure host-side KVM/SDL/OpenGL, not an ALOS OpenGL implementation.

On Windows, `run-debug.ps1` builds and runs the OS in a second PowerShell window and follows `serial.log` using `logs.ps1`. It uses four vCPUs and tries WHPX with a TCG fallback. Use `-Accel tcg` to select TCG, or `run.ps1 debug` to start paused for GDB.

## Regression testing

Build the runtime image as above. The runner also uses an image named `alos-build` for Ext4 disk creation and `e2fsck` checks; the runtime image provides the required utilities and can be tagged for this role:

```powershell
docker tag alos-runtime alos-build
.\ports\chromium\scripts\test-vm.ps1
.\ports\chromium\scripts\test-vm.ps1 -Runtime -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -Runtime -SkipBuild -Cpu max
```

The runner builds kernel/userland, refreshes staging, creates a separate temporary Ext4 disk, executes native tests in headless QEMU with virtio-net and finally checks the disk with `e2fsck` after replaying its journal. It defaults to one CPU; `-Smp 4` exercises four. It preserves the working `disk.img` but rebuilds `fs_root`, so use a separate checkout if staging must be preserved. `-SkipBuild` requires existing binaries and ISO to match the sources.

For experimental Chromium, `-ContentShellPath ... -MeasureBoot` records host-side startup and first-paint timings; see [measurement details](docs/chromium-port.md).

The default suite covers mmap, fork, exec, threads, VFS and SLIRP gateway ping. `-Runtime` adds SIMD context switching, TLS, clocks, pthread, floating-point parsing/printf and C++ CRT/TLS tests. `qemu64` covers the FXSAVE path; `max` exercises XSAVE/AVX. Some mmap tests deliberately fault child processes; completion markers and assertions determine success.

The optional `-ComplexCpp` suite requires a separately built `complex-cpp-test` linked against the target upstream C++ archives. See [Chromium runtime build instructions](docs/chromium-port.md).

For GUI changes, exercise the official desktop interactively: launch GUI Demo from Apps, move/resize windows, check focus and input, and close clients.

## QEMU Configuration

### Storage
- Ext4 disk image: `disk.img`
- Current storage driver: ATA/IDE PIO
- Planned next-generation storage: AHCI/SATA DMA, then NVMe

### Networking
- The Windows runner and default QEMU Make target use VirtIO-net with user-mode networking; TAP and other network targets are also available
- `run.ps1` and `make run-qemu` forward host TCP port `8080` to guest port `80` (for example, `curl http://localhost:8080/` when the guest HTTP server is running)
- PCnet and Intel E1000E drivers are also present in the tree

### Debugging
- Kernel serial output is available through `serial.log` or QEMU stdio depending on the target
- `make debug` exposes the QEMU GDB server on TCP port `1234`
- `run-debug.ps1` + `logs.ps1` provide a convenient live-debug workflow on Windows

## License

This project is intended for educational purposes. Educational use is not itself a license grant.

The tree contains third-party code, including FreeType and imported musl routines. Preserve their notices and consult the bundled licenses, including `ports/chromium/MUSL-LICENSE`, `src/userland/libc/COPYRIGHT.musl` and `src/userland/libm/COPYRIGHT.musl`. Native userland links the separate target `libm.a`; Chromium never links host libc, libm or CRT.

## Contributing

Contributions are welcome!

Read [AGENTS.md](AGENTS.md) for repository conventions and architectural constraints. Keep kernel compilation flags intact, use French comments where consistent with surrounding code, and include native regression coverage for runtime/ABI changes.
