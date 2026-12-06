# Upstream source

Source: Fuchsia `src/lib/unwinder`

Revision: `d6be97150582a56d5b731e686ad507dd17686b00`

Only files needed by the standalone host build are imported. See `LICENSE`.

## Standalone changes

Changed source-root fit includes to `<lib/fit/function.h>` in `memory.h`, `unwind.h`, and `unwinder_base.h`. Replaced range formatting in `Registers::Describe()` with an equivalent join because libstdc++ 14 does not provide the required range formatter.

File-backed memory can supply a named decompressed section. CFI lookup uses that
section's memory and expanded size for frame entries and instructions. A
compressed `.eh_frame` uses a bounded linear search at its linked address so
PC-relative fields resolve correctly. ELF class probing handles short reads.

Process-backed modules can specify the mapped ELF header address separately from
the load bias used for linked virtual addresses. This supports fixed-address
executables during live unwinding.

Arm64 CFI tracks explicit and toggled DWARF return-address signing states.
When the target supplies an instruction PAC mask, CFI uses it for signed
return addresses. Frame-pointer unwinding also applies it before checking
whether a saved return address points into executable code.
