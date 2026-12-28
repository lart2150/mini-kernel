# mini-kernel

Build environment for **out-of-tree loadable kernel modules** for the TiVo **Mini** (A93, TE4
21.11.1; kernel `3.3.8-2.5`, mipsel BMIPS5000, BCM7344). Fork of
[roamio-kernel](https://github.com/lart2150/roamio-kernel): the Mini kernel comes from the same TiVo
build job (banner `#1 SMP Mon Mar 28 04:25:15 PDT 2022`, the Roamio's is 24 s later) and the same
Broadcom base, but with its **own config**, which changes struct layout, so Roamio modules must not be
loaded on a Mini or vice versa.

```
vermagic = 3.3.8-2.5 SMP mod_unload BMIPS 32BIT      (same string as the Roamio)
```

The device kernel has **no modversions**, so there is no CRC table to match; imports only have to
resolve by name. Struct layout still has to match, and this tree is checked against the device
kernel for that (see below).

## Status

| Step | State |
|---|---|
| device kernel = offline image | `mini/te4-21.11.1/kernel/Image` kallsyms (24,186) identical to the live `/proc/kallsyms` |
| TE3 (20.7.4d) | same tree and same `.ko` files, all `mod/` modules load and unload on a live TE3 Mini (2026-12-27); see [TE3](#te3-2074d) |
| `symvers/` | 3798 vmlinux exports; 1441 stock-module exports (1432 on TE3) (`bcm7418`, `usbnet`, `input-core`, `hid`, `fat`, …) |
| config fidelity, symbol level (`tools/symdiff.sh`) | dev-only 126 / ours-only 5 (rest is TiVo source, as on the Roamio) |
| whole-kernel functions with the device's size | **99.0%** (89.3% with the Roamio config) |
| whole-kernel struct-offset diff (`tools/offdiff.sh`) | no clusters left (no delta under 4 KiB) |
| code match of the 14 in-tree stock modules (`tools/stockcmp.sh`) | **99.61%**, 10 byte-identical (asix/pegasus/rtl8150: TiVo ioctl, as on the Roamio) |
| load test on a Mini (`mod/hello`, `mod/probe`) | **works** 2026-12-20: insmod/rmmod rc 0; `probe` reads task_struct, net_device (eth0/moca0) and sda `request_queue` limits, all equal to /proc and /sys |

## Mini vs Roamio

From the Mini kallsyms vs the Roamio's and then `symdiff`/`offdiff`/`stockcmp` (config/mini_fragment.config):

- **Release locking**: no `DEBUG_SPINLOCK`, `DEBUG_MUTEXES`, `DEBUG_KMEMLEAK`, `LOCKUP_DETECTOR`,
  `DETECT_HUNG_TASK`, `TIMER_STATS`, `STACKTRACE`, `SCHEDSTATS`, `SCHED_DEBUG`, so `spinlock_t` is
  4 bytes (16 on the Roamio) and `task_struct` differs.
- **Memory**: no `HIGHMEM`, FLATMEM (`bcm7344b0_defconfig` has no `SPARSEMEM_MANUAL`).
- **Built in**: Broadcom MoCA (`BRCM_MOCA`, `moca0`), `POSIX_MQUEUE`, `USB_SERIAL_GENERIC`.
  **Absent**: fuse, ATA/AHCI, MMC/SDHCI, sr/cdrom, UDF, ISO9660, hidraw, crypto deflate/lzo, crc16/crc-itu-t.
  **Module**: `usbnet` (built in on the Roamio).
- **`request_queue` pad is 72 bytes** (96 on the Roamio): the TiVo block evidently holds two locks or
  wait-queue heads, 12 bytes smaller each without `DEBUG_SPINLOCK`. The `scatterlist` and `request` pads
  are the same.
- **`arch_spin_unlock` is an ll/sc increment** of `serving_now` with `sync` in the `sc` delay slot and
  one after, not stock `wmb; sh`. On the Roamio unlock is out of line (debug locks), so it never showed.
  It is inlined into every module that unlocks, so `patches/tivo-spin-unlock-llsc.patch` reproduces it
  (instruction- and register-identical: `evdev`, `loop`, `usbhid` etc. are byte-identical with it).

Loading on the Mini (`ssh -p 2222 root@<mini>` lands in the OpenWrt chroot, host root at `/tivo`):
OpenWrt's `insmod` wants `/lib/modules/<release>`, so use TiVo's busybox through the host root:

```sh
cat probe.ko | ssh -p 2222 root@mini 'cat > /tivo/var/tmp/probe.ko; chroot /tivo /sbin/insmod /var/tmp/probe.ko'
ssh -p 2222 root@mini 'chroot /tivo /sbin/rmmod probe'
```

## TE3 (20.7.4d)

**Nothing in the build changes for TE3**: one tree, one set of `.ko` files for both. The TE3 kernel
(`GZkernel-Gen08-A93` of `20.7.4d.RC15-A93-6`) was compared offline with the TE4 one, 2026-12-27:

| | TE3 vs TE4 |
|---|---|
| banner | `3.3.8-2.5 (build@buildmaster99) (gcc version 4.8.3 (GCC) ) #1 SMP Fri Jun 8 10:17:24 PDT 2018` vs `build@jenkslave-client18`, Mar 28 2022 |
| vermagic | same |
| kallsyms, exports, initcalls, syscall table | identical by name (24,186 symbols, 3798 exports), at different addresses |
| struct offsets (`mips_align_offset_diff.py`, TE3 vs our vmlinux) | no delta under 4 KiB, so config and `tivo-layout.patch` fit as they are |
| code | all 12,238 functions have the same instructions once the guard loads below, `nop`s and addresses are ignored |
| stock modules | `bcm7418.ko` has no `NEXUS_Cec_*` exports (9 functions) on TE3; the other export lists are the same |

**Guard loads.** The TE3 kernel and its in-tree modules have a dummy `lw zero,0(reg)` in front of nearly
every `jr`/`jalr reg` (16,542 of 17,011 in the kernel, or in the delay slot instead of a `nop`). TE4 has
none. Nothing in stblinux-3.3-2.5 and no option of our gcc/binutils produces it; it looks like a CPU
workaround in TiVo's 2018 compiler, but its purpose is unknown. We don't reproduce it: TiVo's own
`bcm7418.ko` has none on TE3 either (0 of 91,351), and the TE4 kernel runs without it on the same SoC.

**Live test** (.45 on TE3, 2026-12-27, the `.ko` files built for TE4): all 11 modules insmod and rmmod
with no kernel errors. `probe` equals /proc and /sys; `spinor` reads an image identical to the 2026-12-20
dump; `ptrace_on` gives a working `strace` and `strace -f -p`; `bsc` finds the BCM3450 @0x70; `gpiowatch`
sees `ledblink`. `uartdump` was only run with an empty ring.

Consequences:

- `tools/stockcmp.sh` with `DEVMOD` pointed at the TE3 modules scores about 88%, not 99.6%. That is
  the guard loads, not a config error.
- Don't hardcode kernel addresses or match on code bytes (`sys_ptrace` is 3 instructions on TE3, 2 on
  TE4); look symbols up with `kallsyms_lookup_name`, as everything in `mod/` does.
- `symdiff.sh` and `offdiff.sh` take a TE3 kernel through `DEVKS=` / `DEVK=`.

## Bus errors

Reading an address with no register behind it gives a bus error, and the stock kernel panics on one ("Bus error induced panic").
`mod/peek` catches the errors of its own reads through `board_be_handler`, a hook in `do_be()` that nothing else uses. Measured on
the Minis (2026-12-27):

- The error always comes late: the exception points a few instructions after the load, never at it.
- About 1 in 600 goes to the **other CPU** (32 of 20,000 on .94). A first version of peek ignored that, and the Mini froze until the watchdog
  reset it. So each word is now read under `stop_machine()`, and during the read the errors of both CPUs count as ours.
- With that, 32,418 errors on each box with TiVo running: no crash, and the same values every time.
- The bus arbiter keeps the address of the last error at 0x104000cc.

## Crash traces

The Mini's kernel saves nothing when it panics. The boot script asks `readpanic` for a log, but there is no code that writes one (the
Bolt's kernel has it, and the log ends up in `/var/log/kernel`). RAM can't be used either: after a reset all of it reads as noise.
`mod/crashlog` uses the 512-byte RAM of the always-on block (0x10408200), which keeps its contents until the power goes. The bootloader
overwrites words 83-85, so those are left out.

```sh
insmod crashlog.ko            # must be loaded before the crash, so once per boot
cat /proc/crashlog            # after the reboot and another insmod: the last crash
echo clear > /proc/crashlog
```

It keeps about 1 KB of text: the panic message, reason, epc, ra, cause, process and call trace. A freeze that ends in a watchdog reset
leaves nothing. `/var/log/kernel` tells which it was: `reset history=0x100, scratch=0xC0DE0100` is a panic, `history=0x40` the watchdog.

Tested 2026-12-27 with crashes on purpose: a bus error (.45, TE3), `BUG()` and a NULL write inside a timer interrupt (.94, TE4). Each time the
whole trace was there after the reboot. The last one, shortened:

```
crash at 2026-12-28 04:41:48 UTC, 607 s after boot
Kernel panic - not syncing: Fatal exception
Kernel bug detected[#1]:
epc   : e29bf060 level3+0x60/0xd8 [mkcrash]
Process insmod (pid: 12617)
level3+0x60/0xd8 [mkcrash]
level2+0x18/0x24 [mkcrash]
mk_init+0x90/0xa4 [mkcrash]
```

## FUSE

```sh
./fetch-drivers.sh && ./kbuild.sh mod/fuse CONFIG_FUSE_FS=m      # unmodified stblinux source
```

Tested 2026-12-27 on .45 (TE3) with sshfs 3.7.2 from OpenWrt: 8 MB read and 16 MB write with matching md5, 4 readers at once, 300
files, rename, symlink, chmod, append, truncate, running a program from the mount, unmount, rmmod, and the same again after a reload.

OpenWrt's sshfs package depends on `kmod-fuse` for its own kernel, so `apk add` refuses. Unpack instead (`apk extract --allow-untrusted
--destination /root/sshfs` on sshfs, libfuse3-3, glib2, libffi, libpcre2, libintl-full8 and their dependencies) and run it with
`LD_LIBRARY_PATH=/root/sshfs/usr/lib:/root/sshfs/lib`.

Everything below is inherited from roamio-kernel; read "Roamio" as "the device" unless a section
says otherwise (its tables are the Roamio's numbers).

## Usage

Needs docker. The toolchain is built from source in the image, so the docker host arch shouldn't
matter (only x86_64 has been tested).

```bash
git clone --recurse-submodules --shallow-submodules https://github.com/lart2150/mini-kernel.git
cd mini-kernel
./prepare.sh                     # once: builds the image (~5 min), configures, modules_prepare
./kbuild.sh mod/hello            # -> mod/hello/hello.ko
./verify.py mod/hello/hello.ko   # WILL LOAD ON MINI: YES (TE3/TE4)
```

`verify.py` needs only python3 (it has its own ELF reader, `tools/kelf.py`). The device kernel has
no modversions, so instead of CRCs it checks:

- vermagic is exactly `3.3.8-2.5 SMP mod_unload BMIPS 32BIT`. A *missing* vermagic still loads,
  tainted: the device has `CONFIG_MODULE_FORCE_LOAD`, which is how TiVo's `bcmdhd`, `btusb`, `mpod`
  etc. (no vermagic) load. A mismatched one is rejected.
- ELF32 little-endian MIPS, o32, MIPS32 (not R2), not PIC/abicalls
- no FPU instructions. The float ABI tag is only a note: TiVo's proprietary modules are tagged
  hard-float and contain no FPU code.
- `struct module` (`.gnu.linkonce.this_module`) is 0x13c bytes, as in every stock module
- only relocation types the MIPS loader handles (`NONE`/`32`/`26`/`HI16`/`LO16`) in allocated
  sections. `arch/mips/kernel/module.c` indexes its handler table with the raw type and no bounds
  check, so anything else (`PC16`, `GPREL16`, `GOT16`, …) oopses at insmod instead of failing
- no `R_MIPS_26` (`jal`) to an imported symbol: modules load in vmalloc space, far from the kernel,
  so those fail to relocate (Kbuild's `-mlong-calls` prevents them)
- no common symbols (the loader rejects them: "please compile with -fno-common"), and no symbol in
  another reserved section index. On MIPS, `-fcommon` gives `SHN_MIPS_SCOMMON` (0xff03) after
  `ld -r`, and the 3.3 loader would use that as an index into the section table.
- every import is exported by vmlinux, a stock module, or a sibling module in the same directory
  (its `Module.symvers`); unresolved *weak* imports are allowed, as in the loader. For stock-module
  imports it prints which module to load first, e.g.
  `needs input-core loaded first for: input_allocate_device …`
- the imports resolve on **both** TE4 and TE3 (`--te4` / `--te3` checks just one); a module that
  only one of them can load is reported as `only on TE4, NO on TE3` and exits 1
- GPL-only imports only from a GPL-compatible license
- no export that vmlinux already exports (the loader refuses "exports duplicate symbol"). A module
  exporting a stock module's symbols (e.g. our own `input-core.ko`) gets a note: it can't be loaded
  while that stock module is.

On the device, INPUT, HID, FAT and loop are modules, and `bcm7429.ko` exports 1535 Nexus/BXVD/TiVo
symbols (plain `EXPORT_SYMBOL`). `symvers/Module.symvers.stock` lists the stock modules' exports
(`tools/stock_symvers.py <modules dir>`), and `prepare.sh` gives modpost both tables, so it
resolves imports the way the box will.

`prepare.sh` builds in place inside `stblinux/linux`, so the submodule is dirty afterwards
(ignored via `.gitmodules`). The tree is stamped with the toolchain image id, the defconfig and a
hash of `patches/`, the config fragment and `symvers/`. When any of them changes, `prepare.sh`
resets `stblinux/linux` to the pinned release (`git checkout` + `clean`) and starts over, and
`kbuild.sh` refuses a stale tree. Don't keep hand edits in `stblinux/linux`; put them in
`patches/`. `vmbuild.sh` re-extracts its tree for the same reasons.

The analysis tools (`textcmp.py`, `offscan.py`, `offdiff.sh`, `dis_fn.sh`, `ptype.sh`) also need host
MIPS binutils (`apt install binutils-mips-linux-gnu`) and, for `ptype.sh`, `gdb-multiarch`.
`verify.py` needs only python3.

## Layout

| Path | What |
|---|---|
| `stblinux/` | submodule: Broadcom stblinux-3.3 @ tag `stblinux-3.3-2.5` (kernel under `linux/`) |
| `docker/Dockerfile` | CentOS 7 + GNU **gcc 4.8.3** / binutils 2.24, mipsel cross, built from source |
| `env.sh` | image name, `CROSS_COMPILE`; uses `sudo docker` only if plain `docker` doesn't work |
| `config/mini_fragment.config` | appended to `bcm7344b0_defconfig`; derived by diffing the device kernel against our vmlinux |
| `patches/gcc48-from-3.3-3.3.patch` | the gcc-4.8 build fixes Broadcom shipped in 3.3-3.3 (`mm/page-funcs.S`, `brcmstb/memory.c` loop order); the device has the same `__clear_page_start` layout |
| `patches/tivo-weak-llsc.patch` | BMIPS5000 selects `WEAK_REORDERING_BEYOND_LLSC` (`sync` around ll/sc), as on the device |
| `patches/tivo-clear-bit-sync.patch` | `sync` after the `sc` in `clear_bit()`, as on the device |
| `patches/tivo-layout.patch` | pads `scatterlist` (+4 at 0), `request` (+4 after `deadline`), `request_queue` (+72 after `nr_batching`; 96 on the Roamio) to the TiVo offsets |
| `patches/tivo-spin-unlock-llsc.patch` | `arch_spin_unlock` as an ll/sc increment + 2 `sync`, as on the device |
| `symvers/Module.symvers.device` | device vmlinux exports (names; CRC 0) from the kernel image's `__ksymtab` |
| `symvers/Module.symvers.stock` | exports of the device's stock modules, TE4 (`tools/stock_symvers.py`) |
| `symvers/te3/Module.symvers.stock` | the same for TE3; read by `verify.py` only (modpost gets the TE4 list), and not part of the tree stamp |
| `verify.py <ko> …` | static load check against the device (exit 0 = all pass) |
| `tools/kelf.py` | minimal ELF32 LE reader used by `verify.py` / `stock_symvers.py` |
| `fetch-drivers.sh` | copies the FUSE sources from the submodule into `mod/fuse/` |
| `prepare.sh` | one-time: build image, apply `patches/`, configure, `modules_prepare` |
| `kbuild.sh <dir>` | build a module dir against the prepared tree |
| `vmbuild.sh [tag]` | full `vmlinux` of our config in `build/vm-<tag>/` (or `$VMDIR`), for diffing against the device |
| `tools/symdiff.sh` | symbol score + per-CONFIG attribution of one-sided symbols |
| `tools/offdiff.sh` | whole-kernel aligned struct-offset diff → `build/vm-<tag>/offdiff.md` |
| `tools/stockcmp.sh [-q]` | rebuild the in-tree stock modules, compare each with the device's copy |
| `tools/textcmp.py [-v]`, `tools/offscan.py` | per-module code match / diff view, struct-offset scan |
| `tools/flagsweep.sh 'flags' …` | KCFLAGS variants vs the stock modules, one summary line each |
| `tools/cfgcheck.sh <.config>` | fragment lines that didn't survive `oldconfig` |
| `tools/ptype.sh <obj> 'struct x'` | field offsets from our tree (`-g` compile + gdb `ptype /o`) |
| `tools/dis_fn.sh dev\|ours <fn>` | disassemble one function from the device image or our vmlinux |
| `tools/avrt/` | userland tool (freestanding MIPS, `build.sh`): talks to the crypto chip U5 on ttyS1. `avrt id` prints TSN + chip id, `avrt unlock FRAMES WAIT_US` replays a captured unlock and times it. Resets the chip, so run it only while nothing holds ttyS1 |
| `mod/hello/` | smoke-test module |
| `mod/probe/` | layout smoke test: prints task_struct / net_device / request_queue fields to compare with /proc, /sys |
| `mod/spinor/` | raw **read-only** SPI NOR access via HIF_MSPI (no SPI/MTD in the kernel): `/proc/spinor` image, `/proc/spinor_info` regs + JEDEC/SR/SFDP. Mini: Spansion `01 40 14`, 1 MiB, identical to the /dev/mem boot-window dump |
| `mod/peek/` | read-only register / kernel-memory peek: `echo "<phys> <nwords>" > /proc/peek` (hex; 0x10000000-0x10ffffff) or `echo "sym <name> <n>"`; `/proc/uarts` decodes UARTA/B/C, pinmux, UART router. A register that doesn't exist shows as `--------`; see [Bus errors](#bus-errors). A read that the bus never answers would still hang the box: a read just past BSCA's end (0x10406254) did that before, and has not been tried again. Reading can have side effects (FIFOs, clear-on-read) |
| `mod/calllog/` | logs which process opens which file, runs which program and connects where, for the whole box, without stopping anyone as strace does. `echo on > /proc/calllog; cat /proc/calllog`, `echo off`. Filters by process, path and kind of call: see the top of the source. Same source as in bolt-kernel |
| `mod/crashlog/` | keeps the crash trace across the reboot, see [Crash traces](#crash-traces) |
| `mod/fuse/` | the kernel's own FUSE driver (sources copied by `fetch-drivers.sh`), see [FUSE](#fuse) |
| `mod/ptrace/` | **restores ptrace(2)**: TiVo built `sys_ptrace` as `return -EPERM` (all other ptrace code is stock and intact); module = stock 3.3 `sys_ptrace`/`ptrace_attach`/`ptrace_traceme` on the kernel helpers (kallsyms), swapped into `sys_call_table[4026]`. strace (incl. `-p`, `-f`) and gdbserver work |
| `mod/bsc/` | read-only I2C on the four BSC controllers: `echo "scan d" > /proc/bsc`, `"read d 70 00 4"`, `"rd b 50 16"`; BSCA (HDMI DDC, Nexus) needs `a!`. Mini: BSCD has the BCM3450 (@0x70, ID 0x3450); BSCA gives the TV/sink EDID @0x50; BSCB/BSCC unwired |
| `mod/gpiowatch/` | read-only GPIO change logger: 10 ms sampling of all GIO/GIO_AON DATA+IODIR, `cat /proc/gpiowatch` (ring of changes + per-pin counts), `ignore=` TiVo pins (default 72 = Ethernet-activity pad) |
| `mod/ledblink/` | blinks the front LED (TiVo GPIO 6) through TiVo's exported `gpioSet` (needs gpio.ko), then restores it |
| `mod/mocainfo/` | prints the `bmoca.0` platform data (chip, MoCA hw_rev/band, MAC, 3450 wiring, core window). Touches no MoCA hardware (the core is clock-gated while off) |
| `mod/uartsniff/` | passive byte logger for one 8250 UART (default ttyS1 = UARTB, the Mini's serial-crypto link): wraps the port's `serial_in`/`serial_out`; `cat /proc/uartsniff > cap.bin` (raw records), decode with `tools/uartb_decode.py` (echo removal, SOH/STX/ETX/EOT framing with DLE escapes, Adler checksum) |
| `mod/uartdump/` | exports an already-loaded uartsniff's ring via kallsyms (`uartsniff:ring`), used to rescue a capture without reloading |

The analysis tools use the device kernel unpacked in the tivo-image repo
(`mini/te4-21.11.1/kernel/{Image,kallsyms.txt}`, stock modules under
`mini/te4-21.11.1/unpacked/root/platform/lib/modules`) and its `tools/` (`sym_diff.py`,
`roamio_symscore.py`, `mips_align_offset_diff.py`, `roamio_kextract.py`).

## Toolchain

The device banner is
`Linux version 3.3.8-2.5 (build@jenkslave-client18) (gcc version 4.8.3 (GCC) )`. "(GCC)" with no
vendor pkgversion means an unmodified GNU release build, so the image builds exactly that: gcc
4.8.3 and binutils 2.24 (contemporary, May 2014 / Dec 2013) from ftp.gnu.org. The tarballs were
checked against their GNU signatures (gcc: Richard Guenther `3AB00996FC26A641`, binutils: Tristan
Gingold `C3126D3B4AE55E93`) and their sha256s are pinned in the Dockerfile. C only, no libc: the
kernel needs neither libc nor libgcc. Our kernel banner reads the same `gcc version 4.8.3 (GCC)`.

CentOS 7 (`centos:7`, packages from vault.centos.org) keeps 3.3-era host tools: perl 5.16
(`kernel/timeconst.pl` fails on perl >= 5.22) and make 3.82. The base image does not affect the
generated code; it only provides host tools.

This binutils' `nm` writes sign-extended 64-bit addresses (`ffffffff8…`) into `System.map`; the
tools mask them.

**History:** this env started on Broadcom's prebuilt `stbgcc-4.8-0.5` (a `4.8.3 20140401
(prerelease)` snapshot; no distro shipped a 4.8.3 MIPS cross compiler). Against the stock modules:

| | stbgcc-4.8-0.5 | **GNU gcc 4.8.3** |
|---|---|---|
| stock modules matched (weighted) | 98.49% | **99.62%** |
| byte-identical modules | 6 | **10** |
| whole-kernel same-size functions | 96.3% | **99.0%** |

Before switching, `tools/flagsweep.sh` ruled out flags: 33 KCFLAGS variants (every `-mtune`, `-Os`,
scheduling, block reordering, inlining, IPA, loop, IRA, …) all matched worse or the same. The
stock Kbuild flags (`-O2 -march=mips32 -mlong-calls -msoft-float -G 0 -fno-pic`, no `-mtune`) are
TiVo's. Neither side uses MIPS32r2 instructions.

## Stock module code match

`tools/stockcmp.sh` builds the 14 in-tree modules TiVo ships, in the `vmbuild.sh` tree, and
compares each with the device's copy. `tools/textcmp.py` masks relocated fields and reports the
share of the device's instructions matched in order. TiVo strips local symbols, so the comparison
is per section, not per function.

| module | .text insns dev / ours | matched |
|---|---|---|
| cdc-acm, evdev, fat, ftdi_sio, input-core, loop, usbhid, vfat, nls_cp437, nls_iso8859-1 | same | **100% (byte-identical)** |
| hid | 13672 / 13672 | 100.0% (a few words differ) |
| asix | 2676 / 2640 | 98.4% |
| pegasus | 3308 / 3276 | 97.8% |
| rtl8150 | 2128 / 2096 | 95.1% |

Overall (weighted by device instructions, `tools/stockcmp.sh -q`): **99.62%**. Every
`.init.text`/`.exit.text` matches 100%.

asix, pegasus and rtl8150 differ by a **TiVo source change**: their `*_ioctl()` handles an extra
private command `0x89ff` (`SIOCDEVPRIVATE+15`, `CAP_NET_ADMIN`) that copies the adapter's USB
`idVendor`/`idProduct` to user space. No layout implications. The device modules also leak TiVo's
build tree: `/cde/hudson/workspace/b-tcdkernel-mira-4-12-release-mipsel/srcroot/os/linux-3/3.3/`.

TiVo's modules have no `.pdr`/`.comment` sections (ours have both); they are stripped (no local
symbols either), which does not affect code.

Not compared: proprietary modules (`bcm7429`, `tv_bcm7429`, `frontpanel`, `gpio`, `ircatch`,
`router`, `mpod`, `ubuddy`), TiVo-only GPL source (`ad-iosched`, `hid-tivo`, `znusb`), and modules
without vermagic, i.e. built against another kernel (`bcmdhd`, `btusb`, `bthid`, `tr`).

## Barriers

- `tivo-weak-llsc.patch`: TiVo's kernel emits `sync` around every ll/sc sequence
  (`CONFIG_WEAK_REORDERING_BEYOND_LLSC`). The option is a hidden bool that no Broadcom 3.3 release
  selects for BMIPS5000, so it takes a Kconfig patch.
- `tivo-clear-bit-sync.patch`: TiVo also puts a `sync` straight after the `sc` of `clear_bit()`,
  inside the retry loop: 374 sites in the device kernel (153 `and`, 221 `li ~mask; and`), 0 in stock.
  No other bitop or atomic has it, and no Broadcom release (3.3 2.5–4.4, 3.14) has it. Probably a
  BMIPS5000 workaround, so module code needs it too. Our vmlinux has exactly 153 + 221 sites.

Without these, our modules would lack barriers the rest of the kernel has (rare SMP-only
failures rather than obvious crashes).

## Config fidelity (symbol level)

`tools/symdiff.sh` compares the device kallsyms (decoded from the kernel image) with our
System.map and attributes each one-sided symbol to the `CONFIG_*` that gates it. Highlights of what
`bcm7429b0_defconfig` had wrong:

- struct-relevant: `DEBUG_SPINLOCK`, `DEBUG_MUTEXES`, `DEBUG_KMEMLEAK`, `HIGHMEM`, `PM_RUNTIME`,
  netfilter/conntrack, `NET_SCHED`, `SCHEDSTATS` (`task_struct`), no `HIGH_RES_TIMERS`
- built in on the device: usbnet, fuse, ext2/ext3 + JBD, squashfs (xz/lzo), cfg80211, TUN, USB serial core
- modules on the device: INPUT core, HID (+ `HIDRAW`, `USB_HIDDEV`), FAT/VFAT, loop, NLS, asix/pegasus/rtl8150, cdc-acm, ftdi_sio
- absent on the device: MTD (all of it), SPI, MoCA (Broadcom's), NFS/SUNRPC, bridge, ext4, VT, USB_MON, CFQ/deadline

The 264 device-only symbols left are TiVo source, not config: Entropic c.LINK MoCA built in
(`Clnk_*`, `HostOS_*`, `emoca_*`), crashall / panic log / `contigmem` / gioctl / `tivo_partition`,
AHCI core-dump-to-swap, an Atheros switch (`athsw_*`), cmdline whitelisting, and block-layer write
credits (`queue_credit_*`, `queue_writes_per_sec_*`, `queue_requests_{read,write}_*`).

## Whole-kernel struct-offset diff

`tools/offdiff.sh` runs tivo-image `tools/mips_align_offset_diff.py`, the MIPS port of the Bolt
`align_offset_diff.py`. It aligns about 12.6k functions present in both kernels, with immediates
masked, and records every aligned load/store/addiu pair whose offset differs (182k pairs). A moved
field shows up as the same (ours → device) pair across many functions. `%lo(symbol)` immediates are
excluded by tracking registers loaded with `lui`. The big leftover deltas (+16384, −49152, …) are
absolute addresses whose `lui` the tracker doesn't see, so they are noise.

| Cluster (ours → device) | Cause | Fix |
|---|---|---|
| `scatterlist` +4 from offset 0; `ata_queued_cmd` +4 and `ata_port` +128 (= `qcmd[32]` × 4) | TiVo field at the head of `struct scatterlist`. It is the `DEBUG_SG` layout, but the device never writes or checks `SG_MAGIC` (`sg_init_table`/`sg_next` have no magic store and no trap) | pad in `tivo-layout.patch`, `DEBUG_SG` off |
| `usb_device` −4 from 0x2ec (`quirks` 0x304 → 0x300) | `usb_device.usb_classdev` | `# CONFIG_USB_DEVICE_CLASS is not set` |
| `request` +4 from `timeout_list` (0xbc) | TiVo field after `deadline` | pad in `tivo-layout.patch` |
| `request_queue` +96 from `dma_drain_size` (0x320): tags, timeout, `limits`, `flush_rq` | TiVo per-direction request limits / congestion thresholds after `nr_requests` (device `blk_queue_congestion_threshold` reads 784/788 and writes 792–804; `queue_requests_{read,write}_*` sysfs) | 96-byte pad after `nr_batching`. **`nr_congestion_on/off`, `nr_batching` keep our offsets and must not be used from modules** |

After the fixes no cluster remains; with gcc 4.8.3 there are no small-delta rows at all. BUG
traps: ours 1370 `tne` / 223 `break`, device 1371 / 225.
