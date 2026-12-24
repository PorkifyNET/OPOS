# Windows programs on OPOS

How unmodified Windows programs (`.exe`) can run on OPOS, what OPOS
needs for that, and in which order to build it. Status: plan, nothing
built yet. `docs/linux-programs.md` and `docs/linux-compat.md` describe
the Linux layer this plan builds on; `docs/packages.md` already has
`platform: windows` in the package format, hidden until this works.

## Approach: Wine, unchanged, as a Linux program

Two ways were considered.

1. **An own Windows layer in the kernel**: a PE loader plus our own
   `kernel32`, `user32`, `gdi32`, `ntdll` and the rest. Wine has spent
   30 years on this and still has gaps. Not realistic.
2. **Wine as a Linux program** (chosen). Wine is a Linux program that
   loads Windows programs and supplies the Windows libraries. OPOS
   already runs unmodified Linux programs. Everything Wine needs from
   Linux that OPOS lacks goes into OPOS's Linux layer, not into Wine.

Why 2:
- The project rule: third-party software runs unchanged. Wine is built
  from a pinned release with a checked SHA-256, like every other Linux
  package (`store/linux/<name>/`), and is not patched.
- Wine is LGPL 2.1 or later, so OPOS may redistribute it with its
  license and its source.
- Every gap filled for Wine also helps other Linux programs: Unix
  sockets, shared memory, a Wayland display server, ALSA sound.
- Wine's "new WoW64" mode (Wine 9 and newer, built with
  `--enable-archs=i386,x86_64`) runs 32-bit Windows programs in a 64-bit
  process. OPOS then needs no 32-bit Linux system calls, only a 32-bit
  code segment (step 1).
- Wine 9 and newer has a Wayland display driver (`winewayland.drv`).
  A Wayland server is much smaller than an X server, so OPOS needs no
  X11.

Checked on 2026-12-08: Wine 11.0 (unchanged, SHA-256
`c07a6857933c1fc60dff5448d79f39c92481c1e9db5aa628db9d0358446e0701`)
builds with musl inside an Alpine 3.25 root, with
`--enable-archs=i386,x86_64` and no X11, Wayland or sound. On Linux it
runs `cmd`, and 64-bit and 32-bit MinGW test programs write files and
catch an access violation. Building with the host's gcc and musl specs
does not work: the host's `libgcc_eh` needs glibc's `_dl_find_object`.
musl finds Wine's `ntdll.so` only through `LD_LIBRARY_PATH`
(`lib/wine/x86_64-unix`). Wine runs from `bin/wine`, a symlink that FAT
cannot keep, so a package starts `lib/wine/x86_64-unix/wine`.
Installed and stripped, Wine is about 500 MB.

On OPOS (QEMU), Wine must sit in `<volume>/Programs/<folder>` so the
sandbox lets it read its own files, and needs an account for a
writable prefix. It then gets as far as `wine-preloader`, which cannot
reserve `0x10000-0x68000000`, `0x7f000000-0x7fff0000` and the top of
user space (gap 1 below), and calls `prctl` (157). Fixed on the way:
`realpath()` failed for every program started from a disk, because
`readlink` refused the folders on the way to the program's own file.

Gap 1 is closed (2026-12-08). User space now looks like Linux: PIE
programs at `0x555555554000`, the dynamic linker and `mmap` from
`0x7f0000000000`, the stack page at `0x7ffffcfff000`, and `mmap` may use
anything from `0x10000` up to `0x7ffffffff000` outside the program,
its heap and its stack. Anonymous `PROT_NONE` pages cost no memory
until `mprotect` makes them usable, and `munmap` of unmapped pages
succeeds. `prctl` (157) answers `PR_SET_NAME`/`PR_GET_NAME`, anonymous
`mmap` ignores its fd, and `clone(CLONE_VM | CLONE_VFORK)` (musl's
`posix_spawn`) runs as a fork. Wine now gets through the preloader and
`ntdll` and starts `wineserver`.

Gap 3 is closed too (2026-12-08): `AF_UNIX` stream sockets with
`SCM_RIGHTS`, a private `/tmp` per confined program, owner-only modes
for its own storage (Wine checks them), `fchdir`, `statfs` and
`fstatfs`. Wine's client now connects to `wineserver`.

Gap 2 is closed for Wine's use (2026-12-08): `MAP_SHARED` of a file
shares pages among the mappings of one open file, which is how
wineserver and its clients share the user shared data and the session
memory; shared anonymous mappings work across `fork`. Wine now gets to
starting `wineboot`.

Gap 5 is closed (2026-12-08): real Linux signal frames (`ucontext_t`
with every register and the FPU state), `rt_sigreturn` of changed
contexts, CPU faults delivered as `SIGSEGV`, `SIGILL`, `SIGFPE`,
`SIGTRAP` and `SIGBUS`, `SA_ONSTACK` with `sigaltstack`, `umask` and
`tgkill`. Wine no longer reports signal errors.

Gap 6 is half closed (2026-12-08): `ARCH_SET_GS` and `ARCH_GET_GS`
give each thread its own GS base, where Wine keeps the TEB. Without it
`wineboot` looped forever on a fault it could not handle. 32-bit code
segments are still missing.

Symlinks (2026-12-08): Wine finds `C:` through the link
`dosdevices/c:` to `../drive_c`. OPOS now stores links on FAT as Cygwin
does (a SYSTEM file with `!<symlink>` and the target) and allows
`:` and the other characters Windows forbids in names, stored as
U+F000 plus the character (`docs/linux-programs.md`). Windows code
runs now.

First Windows output (2026-12-08): `winelaunch cmd /c echo hello`
prints `hello`. What it took:

- 1024 descriptors per process and 1024 open files system wide
  (wineserver keeps a socket, pipe and file per client; at 64 it ran
  out, which looked like `shell32.dll` failing to load), and `poll`
  with up to 1024 entries (wineserver polls them all).
- Copy-on-write: Wine maps read-only views `MAP_PRIVATE`, and the
  session memory wineserver keeps writing must show through until the
  client writes (`Session object id doesn't match`).
- Timed `FUTEX_WAIT` and `FUTEX_WAIT_BITSET` (they returned `ENOSYS`,
  and a thread spun on them).
- `tgkill` and `kill` to processes of the same program (same account
  and private folder): wineserver signals clients it did not start.
- Console descriptors 0-2 passed with `SCM_RIGHTS` (Wine hands its
  standard handles to wineserver), `getrusage`, the `utime` family
  (they check the file and change nothing), and `ENOTSUP` from the
  `xattr` calls (Wine then keeps DOS attributes elsewhere).

First run (2026-12-09): a new prefix now takes about 3 minutes in
QEMU, and the first `cmd /c echo hello` prints `hello` (before, setup
passed Wine's 5-minute wait and the first command failed). Profiling
the guest (RIP samples through the QEMU monitor) found three causes:

- `poll` and `select` slept a whole timer tick even when a pipe had
  data, so every wineserver request waited up to 10 ms. Pipe and
  `AF_UNIX` changes now wake them at once.
- Listing a FAT directory read it from the start for every entry (time
  growing with the square of its size; `system32` has 800 files), and
  every entry read walked the cluster chain. Listings now continue where
  the last call stopped, and a walk follows the chain once.
- Wine makes its 32-bit FS selector with `set_thread_area` through
  `int $0x80`, which OPOS lacked. Wine then loaded a bad selector after
  every system call and recovered from the fault: over 100,000 faults
  a second. OPOS now has the TLS entries and starts programs with null
  FS and GS selectors (they held the boot loader's selector).

Still slow: services that must start within 10 seconds sometimes miss
it. `winedevice.exe` crashes loading `winebus.sys` (heap handle 0; USB
and HID devices) and once `start.exe` failed with `ShellExecuteEx
failed` right after it; neither stops `cmd`. In QEMU, test with AHCI
(`-M q35`): on IDE, disk reads are 20 times slower. Still unimplemented:
`epoll` (Wine falls back to `poll`) and `userfaultfd` (323, optional).

32-bit programs and test programs (2026-12-24): `make windows-tests`
builds `kernel/windows_console_test.c` for 32-bit and 64-bit (console,
file, two threads, a caught access violation). What it took:

- DS, ES and FS are saved and restored on a task switch (32-bit code
  uses them; before, it got another task's selectors).
- A fault in 32-bit code records its code segment (`0x23`) in the signal
  context, and `rt_sigreturn` goes back to 32-bit code. Addresses above
  4 GiB there end the program instead of faulting in ring 0.
- `syscall` in 32-bit code returns `ENOSYS`. On AMD processors its entry
  address was never set, so it jumped to address 0 in ring 0.
- 64 tasks (threads of all programs) instead of 16. Wine ran out while
  making a prefix and reported `error 8`. A new prefix now takes about
  130 seconds in QEMU.

`/tests/musl-segment-test` checks the first three without Wine.

The 64-bit program passes on OPOS as built today. The 32-bit one passes
only with a different musl: Ubuntu's `libc.so` (1.2.4), which OPOS ships,
has a stack protector in `syscall()`. It reads its check value through FS
before and after the call, and Wine changes FS with that very call
(`ARCH_SET_FS`), so musl stops the program at the first fault in 32-bit
code. Alpine's musl (1.2.6), which Wine is built with here, has no
protector there; with it as `MUSL_LIBC_SO`, both programs pass.

Still open: which musl OPOS ships, and which Wine release has the most
complete Wayland driver.

## What OPOS lacks today

From `docs/linux-compat.md` and `docs/linux-programs.md`:

1. **Address space.** Windows programs expect the low 4 GiB: 32-bit
   programs live there, and many load at fixed addresses such as
   `0x400000`. OPOS put PIE programs at `0x04000000`, the dynamic
   linker at `0x10000000` and the stack below `0x80000000`, and
   `mmap` had a 1 GiB area (done: see above). Wine reserves large `PROT_NONE` ranges at
   fixed addresses and expects `MAP_NORESERVE` to cost nothing; OPOS
   backs `PROT_NONE` pages with memory.
2. **`MAP_SHARED`.** Not implemented. Wine and wineserver share
   memory through `mmap` of the same file or memfd.
3. **Unix sockets.** `AF_UNIX`, `socketpair` and passing descriptors
   (`SCM_RIGHTS`) are missing. Every Wine process talks to `wineserver`
   that way. Wayland needs them too.
4. **Waiting on many descriptors.** `poll` and `epoll` must work on
   sockets, pipes and descriptors that wineserver hands out.
5. **Signals with full context.** Wine turns `SIGSEGV`, `SIGILL`,
   `SIGTRAP` and `SIGFPE` into Windows exceptions. It reads and changes
   the registers in `ucontext_t` and returns through `rt_sigreturn`
   (done: see above).
6. **Segments.** Wine uses `ARCH_SET_GS` (done: see above) and runs
   32-bit code with a 32-bit user code segment in the GDT, as Linux
   has (done: see above).
7. **Graphics.** No X11 or Wayland server.
8. **Sound.** No ALSA devices (`/dev/snd`). Wine's `winealsa.drv` uses
   them through alsa-lib.
9. **Package dependencies.** A Windows package needs the Wine package.
   `docs/packages.md` leaves `needs:` and `runtime` packages
   undesigned.

## Order of work

Each step ends with a check in QEMU, and in VMware by the user.

1. **Kernel groundwork, no windows.** Fill gaps 1-6: a Linux-like
   address space for Linux programs (programs and libraries placed
   high, the low 4 GiB left free, reservations without memory),
   `MAP_SHARED` for files and memfd, `AF_UNIX` stream and datagram
   sockets with `SCM_RIGHTS`, `poll`/`epoll` on all of them,
   `ARCH_SET_GS`, a 32-bit user code segment, and changed signal
   contexts. Each gets a small musl test program like the existing
   `musl-*-test`s.
   Check: a `store/linux/wine/` recipe builds Wine without X11 or
   Wayland; `wine cmd /c echo hello` prints in the Terminal; small
   32-bit and 64-bit console test programs (built here with MinGW)
   run, including one that catches an access violation.
2. **Console programs.** Windows console programs run in the OPOS
   Terminal; the Wine prefix (`C:` drive) lives in the account's
   AppData. Files can open an `.exe` with Wine.
   Check: `cmd.exe` takes typed commands; a MinGW-built program reads
   and writes files on `C:` and on the OPOS disk (`Z:`); a program
   that opens a window fails with a clear message, not a hang.
3. **Wayland display server.** In the desktop: a socket at
   `$XDG_RUNTIME_DIR/wayland-0` with `wl_compositor`, `wl_shm`,
   `wl_subcompositor`, `xdg_wm_base`, `wl_seat` (pointer and keyboard
   with an xkb keymap), `wl_output`, and later `wl_data_device` for the
   clipboard. Each `xdg_toplevel` becomes an OPOS window with OPOS
   decorations.
   Check: Wine's `notepad`, `winemine` and `regedit` draw, take the
   mouse and keyboard, resize and close. A GTK or SDL program using
   Wayland directly also works, which helps the Linux side.
4. **Sound.** ALSA PCM devices (`/dev/snd/controlC0`,
   `/dev/snd/pcmC0D0p`: hardware and software parameters, write,
   state ioctls) that feed the OPOS mixer (`docs/sound.md`).
   Check: a Windows program plays a WAV file through `winmm` and through
   `DirectSound`, recorded with the QEMU sound-capture recipe.
5. **Store and desktop.** Design `runtime` packages and `needs:`; Wine
   becomes a runtime package. `platform: windows` packages become
   visible when Wine is installed. Each Windows package gets its own
   prefix in its AppData, a Start menu entry and the normal
   permissions sheet. Running a user's own `.exe` or `.msi` from Files
   stays possible.
   Check: a redistributable Windows program from the Store (for example
   PuTTY, MIT) installs, starts from Start, and uninstalls cleanly.
6. **3D, in software.** OpenGL through Mesa's software renderer
   (llvmpipe) on Wayland `wl_shm`; Direct3D 9-11 through Wine's own
   WineD3D on top of it. Vulkan (Mesa lavapipe) and DXVK later.
   Check: a small Direct3D 9 sample draws. Expect low speed: real GPU
   drivers are a separate, much larger project.
7. **Games and Steam.** Steam and Proton need glibc, 32-bit Linux
   programs, Vulkan and Linux namespaces (`bwrap`). Out of scope until
   steps 1-6 are done; then a separate plan.

## Not planned

- Windows kernel drivers, anti-cheat and copy protection that needs
  them.
- Changing Wine or any Windows program to make it work on OPOS.
- Shipping Windows programs in the Store whose license does not allow
  it. Users can still run their own.
