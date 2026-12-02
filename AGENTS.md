# AGENTS.md - AI Assistant Guide for ALOS

This guide applies to the entire repository. Code and build scripts are the
source of truth; documentation can lag behind active development.

## Project and current priorities

ALOS (Alexy Operating System) is an x86-64 OS written in GNU99 C
and NASM assembly, booted by Limine v10.x on QEMU or VirtualBox. Code comments
are normally in French; identifiers and commit messages are in English.

Preserve scheduler correctness, Ring 0/Ring 3 transitions, TSS handling and
`iretq` restoration before expanding functionality. Current work includes a
multiprocess userland desktop and the native runtime needed to bootstrap a
Chromium port.

Implemented surfaces include:

- GDT/IDT/TSS, interrupts, PMM, VMM and kernel heap.
- Separate user process address spaces, static ELF loading, `fork`, `execve`,
  `waitpid`, per-process working directories and file descriptors.
- Sparse demand-paged mmap regions, memory protections and shared memory.
- User threads, static ELF TLS, SIMD context preservation, private futexes
  and a basic pthread implementation.
- VFS with symlink resolution and an Ext4 driver (extents, 64bit, flex_bg,
  metadata_csum, htree directories, extended attributes, ordered-mode JBD2
  journal; also mounts ext2/ext3), ATA
  bus-master DMA with PIO fallback and PCI/MMIO abstractions.
- Ethernet/ARP/IPv4/ICMP/UDP/TCP/DHCP/DNS, HTTP tools and network drivers.
- Userland shell, display server, compositor and independent GUI applications.

Do not infer full POSIX compliance or a production-ready browser from these
features. Experimental Chromium `content_shell` has rendered Google in QEMU
with a single-process renderer and software graphics. See
`docs/chromium-port.md` for contracts, limitations and recorded milestones.

## Repository map

| Path | Responsibility |
| --- | --- |
| `src/arch/x86_64/` | GDT, IDT, TSS, interrupt/context assembly, CPU and xstate |
| `src/kernel/` | Boot, scheduler, processes, threads, syscalls, ELF, input and logging |
| `src/kernel/uaccess.c` | Checked kernel/user memory transfers |
| `src/kernel/tls.c`, `futex.c`, `thread_lifecycle.c` | Native thread runtime and lifecycle |
| `src/kernel/ipc.c`, `shared_memory.c`, `display.c` | Local IPC, SHM and display ownership |
| `src/kernel/mmio/` | MMIO and PCI MMIO helpers |
| `src/mm/` | PMM, VMM, kernel heap and per-process VM regions (`vm.c`) |
| `src/fs/` | VFS, Ext2/3/4 driver (`ext2.c`, `ext4_*.c`, see `docs/ext4.md`), block/page caches and open-file descriptions (`file.c`) |
| `src/drivers/` | PCI, ATA, network drivers and VirtIO transports |
| `src/net/core/`, `l2/`, `l3/`, `l4/` | Network infrastructure and protocol layers |
| `src/shell/` | Kernel shell and built-in commands |
| `src/config/` | Kernel configuration parser |
| `src/userland/cmd/` | Installed userland utilities, including `/bin/sh` |
| `src/userland/libc/` | ALOS libc, headers, CRT and syscall wrappers |
| `src/userland/desktop/` | Official desktop/display server |
| `src/userland/libgui/` | Client GUI library |
| `src/userland/gui/` | Legacy GUI, rendering helpers, fonts and FreeType |
| `src/userland/*-test.c`, `*-test.cc` | Native regression programs |
| `src/include/` | Shared kernel headers and ABI definitions |
| `disk_structure/` | Filesystem template, configuration and application manifests |
| `ports/chromium/` | Runtime Dockerfile, port scripts, patches and licenses |
| `docs/` | GUI/API, drivers, MMIO and Chromium documentation |

Build outputs include `alos.elf`, `alos.iso`, object files, userland binaries,
`fs_root/`, `iso_root/`, `disk.img` and `disk.vdi`. Some generated files are
tracked: inspect status and avoid accidentally including unrelated rebuilds.
`limine/` contains the bootloader binaries/utility.

## Working safely

1. Inspect `git status --short`, recent commits and the relevant implementation
   before editing. Preserve existing local work, including untracked sources.
2. Make focused changes and update directly related documentation. Follow the
   local formatting rather than imposing one indentation width on all files.
3. Keep the current checkout/branch unless the user requests a different one.
   Do not automatically create branches, stash, reset, rebase, commit or push.
4. Commit only when requested, with an English message describing the change.
   There is no repository-wide requirement for a `claude/` branch prefix or a
   hardcoded session-specific push destination.
5. Do not modify vendored FreeType or imported musl code casually. Preserve
   copyright notices and license files for any imported implementation.

## Build workflows

### Windows: PowerShell, Docker and QEMU

Use Windows paths for host commands. The Makefiles use POSIX shell utilities;
run them inside the supplied Linux Docker environment rather than assuming a
native Windows GCC produces suitable ELF binaries.

```powershell
docker build -t alos-runtime -f ports\chromium\build\Dockerfile.runtime .
.\run.ps1 build
.\run.ps1 run
.\run.ps1 debug
Get-Content .\serial.log -Wait
```

`run.ps1` uses `alos-runtime`, QEMU/EDK2 under `C:\Program Files\qemu`,
virtio-net and host TCP port 8080 forwarded to guest port 80. Debug mode adds
`-s -S` for GDB on port 1234. With `-smp 2` the APs run Ring 3 user threads
(master/slave SMP, see `docs/SMP.md`); native regression runs default to one
CPU (`test-vm.ps1 -Smp <n>`).

**Data-loss warning:** `run.ps1 build` invokes `make clean iso`. The `iso`
target depends on `disk.img`; filesystem staging is rebuilt and `disk.img`
is recreated from `disk_structure/`. `run.ps1 disk` also recreates this disk.
Do not use these commands on a disk containing user data without approval or
a backup. Prefer the isolated regression runner below when preserving it.

### Make targets (Linux or Docker)

| Command | Effect |
| --- | --- |
| `make` / `make alos.elf` | Compile and link the kernel |
| `make userland` | Build libc, applications and native tests |
| `make iso` | Build bootable ISO, disk image and GUI image checks |
| `make fs_root` | Recreate filesystem staging from template and userland |
| `make disk.img` | Recreate the 512 MiB Ext4 disk image (`mkfs.ext4`) |
| `make verify-gui-staging` | Check the official desktop in staging |
| `make verify-gui-image` | Check the official desktop inside the disk image |
| `make run` / `make run-vbox` | Build ISO and start/configure VirtualBox |
| `make run-qemu` / `make run-uefi` | QEMU launch variants; inspect flags first |
| `make run-pcap` / `make run-tap` | Packet capture / TAP networking |
| `make debug` | QEMU with GDB server |
| `make clean` | Remove kernel/ISO/userland build outputs |
| `make distclean` | Also remove Limine |

The Makefile selects `x86_64-elf-gcc`/`ld` when available, otherwise native
GCC/binutils. Other requirements include NASM, xorriso, e2fsprogs, Git and
QEMU or VirtualBox. The runtime image additionally supplies Clang/C++ tools.

### Kernel flags: preserve these invariants

```makefile
CFLAGS = -std=gnu99 -ffreestanding -O2 -g -Wall -Wextra \
         -m64 -march=x86-64 -mcmodel=kernel \
         -mno-red-zone -mno-sse -mno-sse2 -mno-mmx \
         -fno-stack-protector -fno-pic -fno-pie
ASFLAGS = -f elf64 -g
LDFLAGS = -nostdlib -z max-page-size=0x1000
```

The kernel cannot use the red zone, host libc or implicit SIMD instructions.
Userland SIMD is supported through xstate save/restore; that is not a reason
to enable SSE in kernel C. Preserve separate kernel and userland flags and
their respective linker scripts. C++ runtime tests use Clang targeting
`x86_64-unknown-none-elf`, static linking, local-exec TLS, no exceptions/RTTI
and hosted language mode with `-fno-builtin`; do not import a host CRT/libc.

## Architectural contracts

### Memory and process lifecycle

- `vmm.c` handles page tables; `vm.c` tracks per-process regions and faults.
  Do not describe all user memory as identity-mapped or unprotected.
- mmap supports sparse anonymous private reservations, private file mappings,
  SHM/shared anonymous mappings and `MAP_SHARED` regular Ext4 files. The mmap
  arena is `[4 GiB, 64 TiB)`.
- Static ELF `PT_LOAD` segments at least 16 MiB are private demand-paged
  mappings. Faults read and map up to eight contiguous 4 KiB pages, or up to
  32 when a fault continues the prior read. Static TLS faults in its source
  pages before setup. Smaller user images retain the eager loader path.
- RW/NX permissions are enforced for these regions; RWX is rejected.
  `mprotect` does not yet cover ELF segments or the brk heap.
- File `MAP_SHARED` uses a per-inode page cache (`src/fs/page_cache.c`) with
  demand fault-in, zero tail and exit status 135 for new faults beyond EOF.
  PROT_WRITE needs O_RDWR (EACCES). Short VFS reads fail the fault (status
  135). msync harvests dirty PTE D bits from every process mapping the range
  (process-list walk, no reverse map; atomic D-bit clear plus
  vmm_tlb_shootdown, no PCID); fsync does the same harvest/writeback before the device flush.
  munmap, exit/exec and last release write back too, clamped to file size
  (never extends). MAP_PRIVATE faults copy a resident shared-cache page once,
  then stay private. read/write overlay resident
  cache pages; truncation zeroes cached tails. Caps: 64 MiB per object, 16384
  pages globally, no eviction; UP-only locking. SHM/shared anonymous backing
  is eager, limited to 16 MiB per object, and rejects `MADV_DONTNEED`
  (shared file mappings accept it and keep cache pages).
- Fork is copy-on-write: owned private pages (ELF, brk, stack, private mmap)
  get an atomic per-frame PMM share count and read-only PTEs with software
  PAGE_COW/PAGE_COW_RW bits; SHM, MAP_SHARED and page-cache mappings stay
  shared. Write faults (Ring 3 and uaccess/kernel dir writes) reuse the last
  reference or copy; an OOM copy kills with 139 or fails uaccess as EFAULT.
  TLB invalidation goes through vmm_tlb_shootdown(): local flush plus an IPI
  0xF2 to APs whose published CR3 matches, waiting for their ack; freed
  frames/tables are released only after it. Clone updates parent PTEs with
  atomic RMW and flushes after the walk. Never call it under
  g_scheduler_lock.
  Fork duplicates only the calling thread of a multithreaded process.
  There is no swap. Waitpid still exposes
  the raw ALOS status rather than a complete POSIX wait encoding.
- Use checked uaccess helpers for user pointers, including fault-in where
  needed. Keep backing references and cleanup correct across fork/exec/exit.
- Check allocation failure, overflow, alignment and rollback paths. Avoid
  large stack buffers/deep recursion; kernel stacks are bounded.
- mincore reports actual residency without faulting queried data, including
  sparse/PROT_NONE regions and mapped ELF/stack/heap pages. System-memory
  reporting uses boot-usable PMM-managed capacity/free bytes and zero swap,
  not maximum physical address, DIMM inventory or complete process RSS.

### Scheduling and runtime

- Ring 3 threads are preempted; historical Ring 0 sections remain cooperative.
  SMP (`docs/SMP.md`) uses IOAPIC + BSP 1000 Hz LAPIC timer when ACPI MADT is
  present (with PIC 8259 fallback), per-CPU `KERNEL_GS_BASE` state, and
  `syscall`/`sysretq` (keeping `int 0x80` compatible). APs execute Ring 3 code
  and non-blocking SMP-safe kernel fast paths (clocks, getpid/gettid,
  sched_cpu, futex wake / fast EAGAIN, anonymous private mmap/brk, and
  anonymous private page faults); blocking, I/O, TLB-shootdown, and complex
  syscalls/exceptions are handed off to the BSP. Kernel cmdline `nosmp` keeps
  APs parked. PMM, kheap, futex, per-process VM areas, page-table allocation
  (lock-free CAS), and the Ext4 driver's 16 MiB LRU write-back block cache
  (`src/fs/block_cache.c`, flushed before `ata_flush`) are SMP-safe.
- Preserve interrupt frame layout, TSS stacks and `iretq` restoration.
  Keep the idle thread out of ordinary run queues and priority boosting.
- Save/restore per-thread FS/TLS and x87/SSE/AVX state. XSAVE/XRSTOR is used
  when supported, otherwise FXSAVE/FXRSTOR.
- TLS is static ELF Variant II, not dynamic TLS/dlopen. Thread-local errno
  also has a dedicated kernel-backed location.
- Private futexes and basic pthread create/join/detach, mutexes, condvars,
  reader/writer locks, once and keys exist. Rwlocks use mutex/condvar/futex
  blocking, concurrent readers and exclusive writers, with reader preference
  and no FIFO guarantee. Try operations use a nonblocking trylock even on
  the internal gate. Rwlock attributes, timed locks and process-shared
  operation are unsupported; cancellation and barriers remain incomplete.
  Creation attributes support init/destroy, stack size and detach state;
  pthread_getattr_np queries native stacks. Caller-supplied stacks and the
  full scheduling/attribute API are not implemented. gettid is a native
  numeric thread ID, not a cast of the opaque pthread_t.
  Unnamed private POSIX semaphores (sem_init/post/wait/trywait/timedwait)
  block on private futexes; pshared and named semaphores are unsupported.
  getrusage reports SELF/THREAD CPU from PIT thread accounting as user time
  only, exposes process peak resident pages in KiB, and rejects CHILDREN.
- CLOCK_BOOTTIME=2, CLOCK_MONOTONIC_RAW=3 and CLOCK_MONOTONIC_COARSE=4
  share CLOCK_MONOTONIC kernel uptime at millisecond resolution; do not
  imply suspend/resume or NTP support. gettimeofday uses realtime and
  returns zero UTC fields for a supplied struct timezone.
  CLOCK_THREAD_CPUTIME_ID=5 uses current-thread PIT CPU accounting, not an
  uptime alias; avoid double-counting elapsed runtime at context switches.
  CLOCK_REALTIME_COARSE=6 uses realtime at millisecond resolution.
  usleep converts microseconds to seconds/nanoseconds and blocks through
  nanosleep; it is not a busy wait.
  Musl-derived gmtime/gmtime_r, timegm and strftime/strftime_l
  provide UTC calendar support. time, localtime/localtime_r and mktime
  also exist, with UTC as the only local-time profile, not timezone rules.
  strptime uses C-locale parsing; tzset keeps UTC and sets ENOTSUP for
  unsupported TZ names, not a pretend local timezone configuration.
- sscanf/vsscanf, fgets and getc/putc/ungetc (one-byte pushback consumed by fread)
  exist, without a claim of full POSIX scanning/stdio compliance. Locale
  support is limited to C/POSIX/UTF-8 names and C formats.
  sysconf(_SC_NPROCESSORS_ONLN) returns the CPUs scheduling user threads
  and _SC_NPROCESSORS_CONF the CPUs reported by Limine (SYS_SCHED_CPU 340,
  also sched_getcpu/sched_setaffinity for pid 0). With `nosmp`, ONLN is one;
  CONF still reports the detected CPUs.
- Prefer real blocking waits with correct wake/timeout/exit cleanup over
  polling or success-shaped stubs.

### Syscall changes

The ABI uses `int 0x80`: RAX is the number, RDI/RSI/RDX/R10/R8/R9 are the six
arguments, and RAX holds the signed 64-bit result. Numbers are ALOS-defined,
not interchangeable with Linux despite some Linux-like values.

For a new syscall, inspect existing numbers in `src/kernel/syscall.h`, add
the handler and **switch case** in `src/kernel/syscall.c`, and update the
userland declarations/wrappers in `src/userland/libc/include/sys/syscall.h`
and `src/userland/libc/src/sys/syscalls.c` or the relevant libc module.
There is no `syscall_table[]` registration pattern to copy.

Use kernel negative errno returns where appropriate. New POSIX-facing libc
APIs translate failures to their documented errno conventions; older wrappers
are not all normalized. Preserve each API's contract rather than assuming all
wrappers return raw kernel results or all return `-1`.

### GUI and shell

`/bin/gui` is `src/userland/desktop_app`, the only installed userland display
server. The retired monolithic GUI and `/bin/gui-test` are not built or
installed.

Only the display owner maps the framebuffer and consumes hardware input.
Clients use `libgui.a`, SHM ARGB surfaces and bounded native IPC. Keep window
ownership tied to the connection; client exit must not kill the desktop.
Native IPC is not Mojo or generic Unix FD passing.

Desktop chrome uses the user-provided GeomTech Sans Regular/Semibold fonts
under `disk_structure/share/fonts/`, with SIL OFL notices. FreeType hinting
is disabled; a missing or invalid Regular face falls back to the bitmap font.
This does not change application or Chromium typography.

Add applications as separate ELF programs with manifests in
`disk_structure/share/applications/`; launcher `Exec` paths must be absolute
under `/bin`. See `docs/GUI.md` and `docs/GUI-API.md`.
Distinguish `src/shell/commands.c` kernel built-ins from the installed shell
and utilities in `src/userland/cmd/`.

### Drivers and network

Register source/object lists in the Makefile when adding a kernel module.
Reuse PCI/MMIO and network-device abstractions. Packet flow remains
NIC -> Ethernet -> IPv4 -> TCP/UDP and the reverse for transmit.
QEMU Windows/regression scripts use virtio-net; other launch targets differ.
Inspect their flags rather than assuming PCnet everywhere.

The native TCP/IP stack is not a complete POSIX socket API. Passive IPv4
sockets/poll are natively tested. Native epoll create/ctl/wait, edge-trigger
and one-shot behavior are covered by epoll-test and currently pass in the
qemu64/max fleet. Unnamed AF_UNIX stream pairs and SCM_RIGHTS descriptor
passing are implemented for the Chromium/Mojo transport path, but named Unix
sockets and peer credentials are not. A native active TCP connect SYN path
exists and the socket fleet currently passes under qemu64/max; do not infer
complete retransmission/timeout coverage from that result. getaddrinfo has an
IPv4 A-record resolver syscall backed by the native DNS client. Up to 16
distinct queries can wait concurrently on the BSP. Identical names share a
transaction and a wait queue, with per-caller deadlines. The previous live-DNS
regression passed under qemu64. Keep
external-DNS tests separate from the deterministic fleet and use
test-vm.ps1 -DnsOnly when the environment permits real DNS. Native AF_INET SOCK_DGRAM sockets (udp-test)
support bind/connect/AF_UNSPEC, sendto/recvfrom, poll/epoll and blocking
waits; they are unicast-only (no broadcast/multicast/ICMP errors), with a
16-datagram receive queue and 1472-byte payloads. IPv6 and full
socket-option support remain unsupported. Authentication, permissions, sandboxing and ASLR are not complete.
getentropy uses a trusted host-backed legacy VirtIO RNG,
blocks with a bounded wait and fails closed when unavailable; native tests
are not cryptographic health tests. See docs/entropy.md for deployment trust
and driver limits. Never replace required entropy with a deterministic PRNG.

## Validation and debugging

Run the smallest relevant build/test first. Kernel changes need kernel
compilation; libc/ABI changes also need affected userland programs and actual
ALOS/QEMU execution, not merely a host executable test. Documentation-only
changes do not require rebuilding the OS.

The regression runner builds kernel/userland together, refreshes staging and
creates a **separate test disk**, preserving the user's `disk.img`. It rebuilds
`fs_root` in place; use an isolated copy when staging must be preserved. It uses
both `alos-runtime` for compilation and `alos-build` for image creation.
The latter must provide `sh`, `truncate`, `mkfs.ext4`, `debugfs` and `e2fsck`; the root
Dockerfile does not explicitly install e2fsprogs. If this image is missing,
the runtime image can also be tagged for the image-creation step:

```powershell
docker tag alos-runtime alos-build
.\ports\chromium\scripts\test-vm.ps1
.\ports\chromium\scripts\test-vm.ps1 -Runtime -Cpu qemu64
.\ports\chromium\scripts\test-vm.ps1 -Runtime -SkipBuild -Cpu max
```

Use `-SkipBuild` only when outputs match the sources under test. The default
suite runs mmap/fork/exec/threads, VFS and gateway ping checks. `-Runtime`
adds SIMD, TLS, clocks, pthread, floating-point parsing/printf and C++ CRT/TLS
tests. Test both `qemu64` (FXSAVE) and `max` (XSAVE/AVX) for xstate changes.
Faults from deliberately invalid child accesses in mmap-test are expected;
judge the suite's assertions/completion markers, not the absence of faults.

For GUI changes also exercise the real desktop: launcher click, separate
application launch, input/focus, resizing and client termination.

With an instrumented `content_shell`, `-ContentShellPath ... -MeasureBoot`
records host wall-clock milestones in `boot-timings.json`. A first non-empty
paint is not proof of full page load; the primary document's `onload` is
reported separately and does not guarantee completion of dynamic resources.
Polling and serial delivery add timing uncertainty. The report does not
include Chromium RAM.

Use `KLOG_INFO`, `KLOG_ERROR` and `KLOG_DEBUG` from `src/kernel/klog.h`.
Inspect `serial.log` or runner artifacts; do not hide failures by disabling
assertions or returning unsupported-operation success. GDB can load
`alos.elf` and connect with `target remote localhost:1234`.

## Chromium port boundaries

Keep Chromium/LLVM source checkouts and large build outputs **outside this
repository**. Store ALOS integration scripts/patches under `ports/chromium/`.
Keep `docs/chromium-port.md` synchronized with observed results.

The current libc++/libc++abi bootstrap uses LLVM/Clang Chromium 21 at
`bd809ffb4b5f277a661509fbbbf9ea893a545ab0`, installed outside the repo as
`alos-libcxx-21`. It enables localization, Unicode, C++ wide characters and
filesystem/fstream, but disables exceptions/RTTI, timezone database and
random_device. Runtime suites and `complex-cpp-test` pass on both QEMU
`qemu64` and `max`; the C++ test covers `std::atomic_ref`,
`std::ofstream`/`ifstream` and basic `std::filesystem`.
swprintf/vswprintf use a musl-derived wchar_t sink; wide stream I/O uses
UTF-8 and one-wide-character pushback, not general orientation/fwide.
Console and writable-file wide output are supported; read-only writes fail
with EBADF. Native lseek, dup/dup2, partial fcntl, directory streams and
stat/lstat/fstat exist. fopen/fdopen support r/w/a, update and binary modes;
fseek/ftell account for byte pushback, but pending wide pushback makes
ftell/SEEK_CUR unsupported. pread/pwrite preserve the shared cursor and
ftruncate/ftruncate64 extend sparsely or reclaim blocks on shrink.
VFS offsets and node sizes are 64-bit (files above 4 GiB, sparse). POSIX advisory record locks
(F_GETLK/F_SETLK/F_SETLKW) are per-process, keyed by mount+inode, released
on any close of that inode and on exit, not inherited by fork; F_SETLKW
blocks with EINTR on termination and EDEADLK on wait cycles. flock is
bound to the open file description and independent of fcntl locks.
Regular files only; no OFD locks, lockf or mandatory locking; tables are
bounded (ENOLCK). See docs/chromium-port.md and lock-test.
O_CREAT/O_EXCL/O_TRUNC/O_SYNC and fsync are implemented with Ext4 writes
and ATA cache flush. Anonymous pipes block and report EPIPE without SIGPIPE.
Temporary files/directories use exclusive PID/counter names, not random
names. access supports F_OK only; full permission enforcement is unsupported.
Symlinks are followed (40-link limit, ELOOP) and realpath resolves them;
rename replaces targets and moves directories (process cwd paths follow);
link/linkat create hard links. See docs/ext4.md for the on-disk driver. Process environment inheritance/
mutation and uname have native coverage; _exit remains thread-only, so
process-group termination tests explicitly use SYS_EXIT_GROUP.
Earlier passes without localization remain a separate baseline.
Experimental Chromium 140.0.7339.80 `content_shell` has been built and has
rendered Google on the ALOS desktop in QEMU. This observed configuration uses
Ozone ALOS software rendering, a single-process renderer and no sandbox;
targeted Base and Mojo smokes do not establish complete browser, Blink, V8 or
Mojo support. Do not extrapolate to general site compatibility or security.

```powershell
.\ports\chromium\scripts\build-libcxx.ps1 -LLVMDirectory C:\external\llvm-project -OutputDirectory C:\external\alos-libcxx-build
.\ports\chromium\scripts\build-complex.ps1 -LibcxxBuildDirectory C:\external\alos-libcxx-build
.\ports\chromium\scripts\test-vm.ps1 -SkipBuild -Runtime -ComplexCpp -Cpu qemu64
```

The provisional C++ profile disables exceptions/RTTI and several library
features; consult the port document/scripts before expanding it. Imported
musl routines require their MIT notices (`ports/chromium/MUSL-LICENSE` and
`src/userland/libc/COPYRIGHT.musl`).

## Further references

- `README.md`: general overview and user workflows.
- `docs/chromium-port.md`: detailed native runtime and port status.
- `docs/ext4.md`: Ext4 driver, journal, features and limits.
- `docs/GUI.md`, `docs/GUI-API.md`: desktop architecture and client API.
- `docs/MMIO-ARCHITECTURE.md`, `docs/DRIVERS.md`: hardware abstractions.
- `MULTIPROCESSING-OSDEV.org`, `OPTIMIZATIONS.md`: development notes.
- OSDev Wiki, Intel x86-64 manuals, Limine protocol and Ext4/JBD2 disk layout:
  background references; verify behavior against the implementation.

Last updated: 2026-11-25.
