# Upstream source

Source: Fuchsia `src/lib/line_input`

Revision: `d6be97150582a56d5b731e686ad507dd17686b00`

Only files needed by the standalone host build are imported. See `LICENSE`.

## Local changes

- `ModalPromptOptions::default_option` sets the option that Enter selects on
  an empty line.
