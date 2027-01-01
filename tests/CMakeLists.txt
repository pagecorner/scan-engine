# scan-engine: host tests, run by CTest.
# Copyright (C) 2026 Petar Popov
# GPL-2.0-or-later with the SANE exception; see README.md and COPYING.

add_executable(engine_host_test engine_host_test.c)
target_compile_options(engine_host_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(engine_host_test PRIVATE engine Threads::Threads)
# The test puts a scanner at the USB port, for which the backends need not wait, and counts network sockets.
foreach(function socket usleep sanei_usb_init sanei_usb_exit sanei_usb_set_android_fd sanei_usb_scan_devices
    sanei_usb_find_devices sanei_usb_attach_matching_devices sanei_usb_open sanei_usb_close
    sanei_usb_get_vendor_product sanei_usb_get_vendor_product_byname sanei_usb_control_msg
    sanei_usb_write_bulk sanei_usb_read_bulk)
  target_link_options(engine_host_test PRIVATE LINKER:--wrap=${function})
endforeach()

# One CTest test per host test; the names must match the table in
# engine_host_test.c.
foreach(name
    gray_page_is_one_header_its_rows_and_a_good_end
    colour_16_bit_rows_pass_through_unchanged
    three_pass_page_has_a_header_per_colour_frame
    page_of_unknown_height_still_ends_cleanly
    backend_error_ends_the_page_with_its_status
    backend_error_right_after_start_never_hangs
    app_closing_the_pipe_cancels_the_page
    cancel_from_another_thread_ends_the_page_promptly
    sigpipe_stays_ignored_after_every_kind_of_page_end
    sigpipe_stays_ignored_after_a_pixma_style_reader_is_joined
    app_closing_the_pipe_on_a_later_page_is_a_write_error
    large_page_streams_in_bounded_memory
    linked_backends_are_found_by_name
    release_backends_initialise_and_list_no_device
    linked_backends_read_their_upstream_conf
    usb_fd_stays_open_until_its_handle_closes
    usb_fd_is_closed_when_no_device_opens
    opening_a_usb_pixma_asks_for_no_network_socket
    usb_open_without_an_fd_is_refused_and_leaves_usb_free
    second_usb_handle_is_busy_until_the_first_closes
    every_release_backend_looks_for_the_scanner_on_each_descriptor
    hp5590_opens_its_scanner_after_one_of_another_backend
    hp5590_gives_each_short_sheet_of_a_stack_its_page
    hp_open_ends_with_an_error_when_its_scanner_falls_silent
    hp_opens_or_ends_with_an_error_when_answers_are_empty
    hp_reads_once_more_after_each_empty_answer
    hp_waits_once_for_more_after_an_empty_answer
    hp_asks_another_scanner_of_the_same_name_for_its_model
    hp_scanner_that_does_not_know_an_option_opens_without_it
    log_holds_errors_of_the_engine_and_its_backends_and_nothing_of_a_page
    log_message_is_one_whole_line_that_leaves_errno_alone
    log_that_nobody_reads_never_holds_the_engine
    a_second_log_takes_the_place_of_the_first)
  add_test(NAME ${name} COMMAND engine_host_test ${name})
endforeach()

# The avision backend's reader thread and temporary files. avision.c is compiled into the test,
# from a system include directory so that only the test's own warnings count.
add_executable(avision_reader_test avision_reader_test.c)
target_include_directories(avision_reader_test SYSTEM PRIVATE ${SANE}/backend)
target_compile_options(avision_reader_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(avision_reader_test PRIVATE sane_engine sane_common)
# A test makes the reader thread fail to start.
target_link_options(avision_reader_test PRIVATE LINKER:--wrap=pthread_create)

# The names must match the table in avision_reader_test.c.
foreach(name
    page_ends_with_all_its_rows
    command_failing_before_the_read_loop_ends_the_page
    file_failing_before_the_read_loop_ends_the_page
    rear_file_failing_before_the_read_loop_ends_the_page
    failure_in_the_read_loop_ends_the_page
    cancel_ends_a_reader_in_a_usb_transfer
    cancel_before_the_first_rows_of_a_colour_page_ends_the_reader
    cancel_ends_a_reader_that_waits_for_room_in_the_pipe
    flipping_duplex_front_page_ends_with_all_its_rows
    flipping_duplex_front_page_that_fails_ends
    cancel_ends_a_flipping_duplex_front_page
    two_sided_scanner_scans_both_sides_without_tmp
    turned_over_back_page_has_every_row_from_the_top_down
    every_sheet_has_its_whole_back_page
    back_page_that_finds_no_room_ends_the_front_page
    page_whose_offset_file_finds_no_room_ends_with_an_error
    reader_thread_that_does_not_start_ends_the_page
    every_kind_that_needs_a_temporary_file_opens_without_tmp
    scanner_that_gets_no_temporary_file_is_closed_again
    film_scanner_that_fails_to_calibrate_is_closed_again
    cancelled_two_sided_scan_leaves_no_temporary_file
    killed_two_sided_scan_leaves_no_temporary_file
    backend_that_starts_anew_lists_its_scanner_once)
  add_test(NAME avision_${name} COMMAND avision_reader_test ${name})
endforeach()

# How the plustek backend ends its reader thread and a page, and several Scan Jobs with it in one Engine
# process. plustek.c is compiled into the test as avision.c is, and the Engine's table takes it from there.
add_executable(plustek_reader_test plustek_reader_test.c)
target_include_directories(plustek_reader_test SYSTEM PRIVATE ${SANE}/backend)
target_compile_options(plustek_reader_test PRIVATE -Wall -Wextra -Werror)
target_link_libraries(plustek_reader_test PRIVATE engine sane_common)
# The test puts a scanner at the USB port, whose waits take no time and put the clock forward, lets the
# reader thread begin late, counts how often each end of the pipe is closed, and hides what a descriptor
# leads to.
foreach(function sanei_usb_init sanei_usb_set_android_fd sanei_usb_scan_devices sanei_usb_find_devices
    sanei_usb_open sanei_usb_close sanei_usb_get_vendor_product sanei_usb_write_bulk sanei_usb_read_bulk
    pthread_create usleep sleep gettimeofday pipe close fstat)
  target_link_options(plustek_reader_test PRIVATE LINKER:--wrap=${function})
endforeach()

# The names must match the table in plustek_reader_test.c.
foreach(name
    cancel_ends_a_reader_that_waits_for_room_in_the_pipe
    cancel_ends_a_reader_in_a_usb_transfer
    cancel_ends_a_reader_that_calibrates
    cancel_ends_a_reader_that_waits_for_the_lamp
    cancel_before_the_reader_has_begun_is_not_lost
    scan_after_a_cancelled_one_is_whole
    page_that_fails_ends_with_its_status
    page_ends_with_an_error_at_the_first_read_that_fails
    colour_page_ends_with_an_error_at_the_first_read_that_fails
    page_is_whole_however_short_or_late_its_reads_are
    page_is_whole_when_a_read_fails_after_its_last_row
    page_ends_within_one_usb_time_limit_of_a_read_that_fails
    page_ends_when_the_scanner_falls_silent
    page_that_cannot_be_set_up_ends_with_an_error
    page_ends_with_an_error_when_a_read_of_its_calibration_fails
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_leds
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_dark_strip
    page_does_not_suffer_from_a_failed_read_of_a_calibration_with_a_lamp
    calibration_ends_within_two_usb_time_limits_of_a_read_that_fails
    cancel_at_any_read_of_the_calibration_says_cancelled
    sheet_fed_scanner_without_a_sheet_says_so
    reading_on_after_a_cancel_says_cancelled
    scan_job_after_an_open_that_failed_gives_its_page
    scan_job_on_a_descriptor_of_another_number_gives_its_page
    scan_job_after_the_scanner_was_attached_again_sets_it_up_anew
    another_model_on_the_same_number_gets_its_own_options
    scan_job_that_cannot_tell_the_attach_sets_the_scanner_up_anew
    lamp_timer_does_not_outlive_its_scanner
    scan_job_on_a_scanner_that_stayed_attached_leaves_it_as_it_is)
  add_test(NAME plustek_${name} COMMAND plustek_reader_test ${name})
endforeach()

# ---- licence guards ------------------------------------------------------------

# Configuring with a backend outside licensing/backend-allowlist.txt fails:
# one test for each backend the allow-list header names as excluded.
foreach(excluded
    genesys epson2 epsonds xerox_mfp canon_lide70 kodakaio kvs1025 kvs20xx
    kvs40xx magicolor hp4200 stv680 coolscan3 epson canon630u gt68xx snapscan
    epjitsu pieusb coolscan2)
  set(name allowlist_guard_rejects_${excluded})
  add_test(NAME ${name}
    COMMAND ${CMAKE_COMMAND} -S ${PROJECT_SOURCE_DIR} -B ${CMAKE_CURRENT_BINARY_DIR}/allowlist-guard/${excluded}
            -G ${CMAKE_GENERATOR} -DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM} "-DENGINE_BACKENDS=pixma$<SEMICOLON>${excluded}")
  set_tests_properties(${name} PROPERTIES
    PASS_REGULAR_EXPRESSION "SANE backend '${excluded}' is not in licensing/backend-allowlist.txt")
endforeach()

# check-sane-exception.sh fails on compiled backend/ and sanei/ files without
# the exception, and only on those.
add_test(NAME exception_guard_rejects_compiled_files_without_the_exception
  COMMAND ${CMAKE_COMMAND} -DGUARD=${PROJECT_SOURCE_DIR}/scripts/check-sane-exception.sh
          -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/exception-guard -DNINJA=${CMAKE_MAKE_PROGRAM}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/guards/SaneExceptionGuardTest.cmake)

# check-licence-notices.sh fails on an Engine source file outside third_party/
# without the exception.
add_test(NAME notice_guard_rejects_engine_sources_without_the_exception
  COMMAND ${CMAKE_COMMAND} -DGUARD=${PROJECT_SOURCE_DIR}/scripts/check-licence-notices.sh
          -DWORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/notice-guard
          -P ${CMAKE_CURRENT_SOURCE_DIR}/guards/LicenceNoticeGuardTest.cmake)

# ---- network guard -------------------------------------------------------------

# No C code linked into the Engine can reach the network, whichever backend runs.
set(linked $<TARGET_FILE:engine> $<TARGET_FILE:sane_engine> $<TARGET_FILE:usb> $<TARGET_FILE:jpeg>
    $<TARGET_OBJECTS:engine_jni_check>)
add_test(NAME linked_code_has_no_way_to_the_network
  COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} "-DFILES=$<JOIN:${linked},$<SEMICOLON>>"
          -P ${CMAKE_CURRENT_SOURCE_DIR}/guards/NoNetworkGuard.cmake)

# A hang fails its test instead of holding the run: every test above runs in
# about 2 s or less.
get_property(host_tests DIRECTORY PROPERTY TESTS)
set_tests_properties(${host_tests} PROPERTIES TIMEOUT 60)
