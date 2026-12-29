add_executable(local_inferior local_inferior.cc)
target_compile_options(local_inferior PRIVATE -O0 -g -gdwarf-4 -fno-omit-frame-pointer)
target_link_options(local_inferior PRIVATE -Wl,--build-id)
configure_file(local.script.in local.script @ONLY)
add_test(NAME zxdb_version COMMAND zxdb --version)
set_tests_properties(zxdb_version PROPERTIES PASS_REGULAR_EXPRESSION "Version: [0-9]+")
add_test(NAME local_debugging
  COMMAND zxdb --enable-debug-adapter --debug-adapter-port=0
    --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
    --symbol-path=$<TARGET_FILE:local_inferior>
    --script-file=${CMAKE_CURRENT_BINARY_DIR}/local.script)
set_tests_properties(local_debugging PROPERTIES
  ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1
  TIMEOUT 45
  LABELS integration)

# Startup commands must wait for the local agent's handshake. quit --force exits without the
# detach prompt, so the test doesn't wait for interactive input.
add_test(NAME local_execute_run
  COMMAND zxdb --execute=run "--execute=quit --force" -- $<TARGET_FILE:local_inferior>)
set_tests_properties(local_execute_run PROPERTIES
  ENVIRONMENT "FUCHSIA_ANALYTICS_DISABLED=1;HOME=${CMAKE_CURRENT_BINARY_DIR}"
  TIMEOUT 15 LABELS integration)

add_library(peer_exit_library SHARED peer_exit_library.cc)
add_executable(peer_exit_inferior peer_exit_inferior.cc)
target_link_libraries(peer_exit_inferior PRIVATE pthread ${CMAKE_DL_LIBS})
add_test(NAME local_peer_exit
  COMMAND zxdb --enable-debug-adapter --debug-adapter-port=0
    "--execute=set console-mode = shell" --execute=run
    --script-file=${CMAKE_CURRENT_SOURCE_DIR}/local_peer_exit.script
    -- $<TARGET_FILE:peer_exit_inferior> $<TARGET_FILE:peer_exit_library>)
set_tests_properties(local_peer_exit PROPERTIES
  ENVIRONMENT "FUCHSIA_ANALYTICS_DISABLED=1;HOME=${CMAKE_CURRENT_BINARY_DIR}"
  TIMEOUT 15 LABELS integration
  PASS_REGULAR_EXPRESSION "inferior done"
  FAIL_REGULAR_EXPRESSION "a peer did not stop;Cannot stop task for module inspection;Cannot safely release process;Timeout waiting for pattern")

configure_file(local_exit.script.in local_exit.script @ONLY)
add_test(NAME local_nonzero_exit
  COMMAND zxdb --local --enable-debug-adapter --debug-adapter-port=0
    --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
    --script-file=${CMAKE_CURRENT_BINARY_DIR}/local_exit.script)
set_tests_properties(local_nonzero_exit PROPERTIES
  ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 45 LABELS integration)

add_executable(linux_regression_fixture linux_regression_fixture.cc)
target_link_libraries(linux_regression_fixture PRIVATE debug_agent)
add_test(NAME linux_auxv_unreadable_executable COMMAND linux_regression_fixture --auxv)
set_tests_properties(linux_auxv_unreadable_executable PROPERTIES TIMEOUT 10 SKIP_RETURN_CODE 77)
configure_file(local_ignored.script.in local_ignored.script @ONLY)
foreach(disposition IN ITEMS default ignored)
  if(disposition STREQUAL "ignored")
    set(signal_script local_ignored.script)
  else()
    set(signal_script local_exit.script)
  endif()
  add_test(NAME local_sigpipe_${disposition}
    COMMAND linux_regression_fixture --sigpipe ${disposition} $<TARGET_FILE:zxdb>
      --local --enable-debug-adapter --debug-adapter-port=0
      --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
      --script-file=${CMAKE_CURRENT_BINARY_DIR}/${signal_script})
  set_tests_properties(local_sigpipe_${disposition} PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 45 LABELS integration)
endforeach()

# Manual test for automatic attachment across two generations of forks.
add_executable(linux_fork_inferior linux_fork_inferior.cc)
target_compile_options(linux_fork_inferior PRIVATE -O0 -g -fno-omit-frame-pointer)
target_link_options(linux_fork_inferior PRIVATE -Wl,--build-id)

add_executable(linux_lifecycle_inferior linux_lifecycle_inferior.cc)
target_link_libraries(linux_lifecycle_inferior PRIVATE pthread ${CMAKE_DL_LIBS})
target_compile_options(linux_lifecycle_inferior PRIVATE -O0 -g -gdwarf-4 -fno-pie)
target_link_options(linux_lifecycle_inferior PRIVATE -no-pie)

if(ZXDB_ARCH STREQUAL "arm64")
  set(watchpoint_before_store 1)
  set(first_trap "🛑 main")
  set(breakpoint_code 1)
  set(ip_register pc)
  set(instruction_size 4)
else()
  set(ip_register rip)
  set(instruction_size 1)
  set(watchpoint_before_store 0)
  set(first_trap "Linux signal 5 (si_code 1)")
  set(breakpoint_code 128)
endif()

foreach(LIFECYCLE_MODE IN ITEMS threads leader-exit exec worker-exec output stepi vfork vfork-exit)
  set(input_option)
  if(LIFECYCLE_MODE STREQUAL "stepi")
    configure_file(local_stepi.script.in local_${LIFECYCLE_MODE}.script @ONLY)
  elseif(LIFECYCLE_MODE STREQUAL "output")
    file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/inferior-input.txt" CONTENT "inferior stdin sentinel\n")
    set(input_option "--inferior-stdin=${CMAKE_CURRENT_BINARY_DIR}/inferior-input.txt")
    configure_file(local_output.script.in local_${LIFECYCLE_MODE}.script @ONLY)
  else()
    configure_file(local_lifecycle.script.in local_${LIFECYCLE_MODE}.script @ONLY)
  endif()
  add_test(NAME local_${LIFECYCLE_MODE}
    COMMAND zxdb --local ${input_option} --enable-debug-adapter --debug-adapter-port=0
      --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
      --symbol-path=$<TARGET_FILE:linux_lifecycle_inferior>
      --script-file=${CMAKE_CURRENT_BINARY_DIR}/local_${LIFECYCLE_MODE}.script)
  set_tests_properties(local_${LIFECYCLE_MODE} PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 15 LABELS integration
    FAIL_REGULAR_EXPRESSION "unexpected process")
endforeach()

if(ZXDB_ARCH STREQUAL "x64")
  add_executable(x87_inferior x87_inferior.c)
  target_compile_options(x87_inferior PRIVATE -O2 -g)

  configure_file(local_x87.script.in local_x87.script @ONLY)
  add_test(NAME local_x87
    COMMAND zxdb --local --enable-debug-adapter --debug-adapter-port=0
      --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
      --symbol-path=$<TARGET_FILE:x87_inferior>
      --script-file=${CMAKE_CURRENT_BINARY_DIR}/local_x87.script)
  set_tests_properties(local_x87 PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 15 LABELS integration)

  set(extra_hardware_test hardware_slots)
  set(check_debug_registers "[zxdb] print -x dr7
0x900005")
endif()

# The same four stores trap before execution on arm64 and after execution on x86.
foreach(store RANGE 1 4)
  math(EXPR watched_at_store_${store} "${store} - ${watchpoint_before_store}")
endforeach()

foreach(SCENARIO IN ITEMS fault_step vfork_breakpoint shared_clone_breakpoint shared_clone_handoff shared_clone_stopped
                          exec_breakpoint hardware_breakpoints
                          ${extra_hardware_test} loader_hook)
  configure_file(local_${SCENARIO}.script.in local_${SCENARIO}.script @ONLY)
  add_test(NAME local_${SCENARIO}
    COMMAND zxdb --local --enable-debug-adapter --debug-adapter-port=0
      --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
      --symbol-path=$<TARGET_FILE:linux_lifecycle_inferior>
      --script-file=${CMAKE_CURRENT_BINARY_DIR}/local_${SCENARIO}.script)
  set_tests_properties(local_${SCENARIO} PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 15 LABELS integration)
endforeach()

foreach(SHUTDOWN_MODE IN ITEMS quit detach frontend-crash)
  add_test(NAME local_shutdown_${SHUTDOWN_MODE}
    COMMAND linux_regression_fixture --shutdown ${SHUTDOWN_MODE}
      $<TARGET_FILE:zxdb> $<TARGET_FILE:linux_lifecycle_inferior>)
  set_tests_properties(local_shutdown_${SHUTDOWN_MODE} PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 20 LABELS integration)
endforeach()

add_executable(static_inferior static_inferior.c)
target_compile_options(static_inferior PRIVATE -g -fno-pie -fno-stack-protector)
set(static_inferior_layout "${CMAKE_CURRENT_SOURCE_DIR}/static_inferior.ld")
target_link_options(static_inferior PRIVATE -nostdlib -static -no-pie -Wl,--build-id
                    "-Wl,-T,${static_inferior_layout}")
set_property(TARGET static_inferior APPEND PROPERTY LINK_DEPENDS "${static_inferior_layout}")

add_executable(nonpie_inferior nonpie_inferior.c)
target_compile_options(nonpie_inferior PRIVATE -g -O1 -fomit-frame-pointer -fno-pie
                       -fasynchronous-unwind-tables -fno-optimize-sibling-calls)
set(stack_test_inferiors static_inferior nonpie_inferior)
if(ZXDB_ARCH STREQUAL "arm64")
  add_executable(fp_inferior nonpie_inferior.c)
  target_compile_options(fp_inferior PRIVATE -g -O1 -fno-omit-frame-pointer -mno-omit-leaf-frame-pointer
                         -fno-optimize-sibling-calls -mbranch-protection=pac-ret)
  list(APPEND stack_test_inferiors fp_inferior)
  target_compile_options(nonpie_inferior PRIVATE -mbranch-protection=pac-ret)
endif()
target_link_options(nonpie_inferior PRIVATE -no-pie -Wl,--build-id -Wl,--eh-frame-hdr)

foreach(inferior IN LISTS stack_test_inferiors)
  set(script_template ${inferior})
  set(unwind_method cfi)
  if(inferior STREQUAL "fp_inferior")
    set(script_template nonpie_inferior)
    set(unwind_method fp)
  endif()
  configure_file(local_${script_template}.script.in local_${inferior}.script @ONLY)
  add_test(NAME local_${inferior}
    COMMAND zxdb --local --enable-debug-adapter --debug-adapter-port=0
      --symbol-cache=${CMAKE_CURRENT_BINARY_DIR}/symbol-cache
      --symbol-path=$<TARGET_FILE:${inferior}>
      --script-file=${CMAKE_CURRENT_BINARY_DIR}/local_${inferior}.script)
  set_tests_properties(local_${inferior} PROPERTIES
    ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 15 LABELS integration)
endforeach()

add_test(NAME local_savedump
  COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/local_savedump.sh
    $<TARGET_FILE:zxdb> $<TARGET_FILE:linux_lifecycle_inferior> $<TARGET_FILE:nonpie_inferior>
    $<TARGET_FILE:peer_exit_library>)
set_tests_properties(local_savedump PROPERTIES
  ENVIRONMENT FUCHSIA_ANALYTICS_DISABLED=1 TIMEOUT 90 LABELS integration)
