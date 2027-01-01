/* -mcmodel=large puts functions in .ltext, which lld places before .eh_frame_hdr. lld sorts that table's offsets as
   unsigned numbers, so code below it lands after code above it, and libgcc (which compares them as signed) finds no
   unwind entry for it: every C++ exception thrown through such a function ends in std::terminate. Placing .ltext
   after .text keeps every offset positive. tools/ci/check_unwind_tables.py fails the build if this comes back. */
SECTIONS {
  .ltext : { *(.ltext .ltext.*) }
} INSERT AFTER .text;
