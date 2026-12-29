# Upstream source

Source: Fuchsia `src/lib/analytics`

Revision: `035cd9a3f29aa16d5d13c9b3b128427769d4344f`

Only files needed by the standalone host build are imported. See `LICENSE`.

## Standalone changes

Changed the source-root syslog include to `<lib/syslog/cpp/macros.h>`. Used pointer-and-length RapidJSON `Key()` calls for compatibility with the system RapidJSON 1.1 headers. Analytics default to disabled on first launch.

The host build embeds the agent environment variable names from Fuchsia’s
`tools/devshell/lib/agents.txt` and `agent_session_ids.txt`.
