> "640K ought to be enough for anybody"

Nolrem is an operating system (OS) designed to be portable, efficient, secure and lightweight - able to run on an i486 with 640KiB of memory, but also designed to take advantage of newer features where available (e.g. designed for SMP, modern security features, etc.). It is a protected mode OS, with virtual memory, a fully multithreaded kernel, and dynamic linking.

It has a graphical user interface (GUI) inspired by Win32.

Minimum hardware requirements:
- i486 or newer CPU
- 640KiB or more general purpose RAM
- VGA compatible or later video (VESA)
- 500KiB disk space

![Screenshot of Nolrem's GUI running with two windows onscreen](docs/image.png)

Supported security features (where supported by hardware):
- user mode instruction prevention (UMIP)
- supervisor mode execution prevention (SMEP)
- supervisor mode access prevention (SMAP)
- flushes branch predictor entering and exiting usermode (IBPB)
- no-execute (NX) pages where supported (PAE used)
- stack smashing protector (SSP)
- full kernel address space layout randomisation for kernel-mode modules/drivers (KASLR)
  - CSPRNG used for this, taking in available timer, RDTSC, RTC, interrupt timestamp and RDRAND (if supported) entropy sources
- indirect branch tracking (IBT) protection

Features to minimise RAM and disk usage:
- supports transparent demand-decompression of memory mapped files, and for these to be discarded and reloaded (and decompressed again) at a per-page as needed
    - used to store and compress fonts, icons, drivers, etc.
- discardable kernel pages of code and readonly data
- relocations to kernel modules are done on-the-fly as accessed, so that kernel module pages can also be discarded
- bitmaps are converted to the drivers native format for faster blitting - these are also discardable per-page and will transparently reload and convert on-the-fly as needed
- kernel stacks are dynamically reduced as stack depth reduces
- the window manager is a clipping window manager, no framebuffers used
- highly compressed region format used for storing screen regions of potentially complex shapes

![Example showing the GUI RAM viewer](docs/ramviewer.png)

Supported hardware and filesystems:
- floppy disk
- FAT12, FAT16, FAT32
- ISO9660 (and extensions), UDF
- VGA, VESA
- PIT, PIC, RTC
- PS/2 keyboard and mice (with scroll wheel support)
- ACPI support

---

Copyright Alex Boxall 2022-2026. 

---

Nolrem is named after the character from Super Paper Mario, Nolrem; who is the counterpart to Merlon, which was the name of my previous operating system ([Merlon](https://github.com/alexdboxall/Merlon)).

![Nolrem from Super Paper Mario](docs/nolrem.png)
