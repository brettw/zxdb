/* Keep the ELF headers writable and the entry point executable. */
ENTRY(_start)
PHDRS {
  headers PT_LOAD FILEHDR PHDRS FLAGS(6);
  note PT_NOTE FLAGS(4);
  text PT_LOAD FLAGS(5);
}
SECTIONS {
  . = 0x400000 + SIZEOF_HEADERS;
  .note.gnu.build-id : { *(.note.gnu.build-id) } :headers :note
  . = ALIGN(CONSTANT(MAXPAGESIZE));
  .text : { *(.text*) } :text
}
