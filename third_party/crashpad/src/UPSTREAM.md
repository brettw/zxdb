# Upstream source

Source: Fuchsia `third_party/crashpad/src`

Revision: `39e1eb23b0a8ab34edce4e4b175f161f7c977b1a`

Subset for reading and writing minidumps on Linux. See `LICENSE`.

The Linux snapshot reader uses per-TID procfs paths for shared-image tasks,
preserves the process ID when reading through a surviving worker,
accepts module locations from the debugger, carries native x86 debug registers
and the arm64 PAC mask into the snapshot, and tolerates
missing CPU frequency counters. The writer accepts a size limit and checks the
layout before reading stack memory for the output file. The minidump reader
accepts module lists without the optional Crashpad info stream and
returns a null system snapshot when the system information stream is absent.
