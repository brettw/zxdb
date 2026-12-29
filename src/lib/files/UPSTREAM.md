# Upstream source

Source: Fuchsia `src/lib/files`

Revision: `035cd9a3f29aa16d5d13c9b3b128427769d4344f`

Only files needed by the standalone host build are imported. See `LICENSE`.

## Standalone changes

Added explicit `<string.h>` includes in `glob.cc` and `scoped_temp_dir.cc` for the host standard library.
