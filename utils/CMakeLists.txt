include_directories(${CMAKE_SOURCE_DIR})

install(PROGRAMS cpp-interpreter.sh DESTINATION ${BIN_SUBDIR})

# a library which causes pread/pwrite/close on chunks to return EIO
add_library(chunk_operations_eio SHARED chunk_operations_eio.c)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  target_link_libraries(chunk_operations_eio dl)
endif()
install(TARGETS chunk_operations_eio DESTINATION ${LIB_SUBDIR})

# converter to xor chunks
add_executable(chunk_converter chunk_converter.cc)
target_link_libraries(chunk_converter ${ZLIB_LIBRARY})
install(TARGETS chunk_converter RUNTIME DESTINATION ${BIN_SUBDIR})

# crc converter
add_executable(crc_converter crc_converter.cc)
target_link_libraries(crc_converter ${ZLIB_LIBRARY})
install(TARGETS crc_converter RUNTIME DESTINATION ${BIN_SUBDIR})

# redirecting bind library
add_library(redirect_bind SHARED redirect_bind.c)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  target_link_libraries(redirect_bind dl)
endif()
install(TARGETS redirect_bind DESTINATION ${LIB_SUBDIR})

# test files generator
add_executable(file-generate file_generate.cc)
install(TARGETS file-generate RUNTIME DESTINATION ${BIN_SUBDIR})

# test files generator which overwrites existing files
add_executable(file-overwrite file_overwrite.cc)
install(TARGETS file-overwrite RUNTIME DESTINATION ${BIN_SUBDIR})

# test files validator
add_executable(file-validate file_validate.cc)
install(TARGETS file-validate RUNTIME DESTINATION ${BIN_SUBDIR})

# test files validator
add_executable(file-validate-growing file_validate_growing.cc)
install(TARGETS file-validate-growing RUNTIME DESTINATION ${BIN_SUBDIR})

# utility for flock() system call
add_executable(flockcmd flockcmd.cc)
install(TARGETS flockcmd RUNTIME DESTINATION ${BIN_SUBDIR})

# utility for posix locks
add_executable(posixlockcmd posixlockcmd.cc)
install(TARGETS posixlockcmd RUNTIME DESTINATION ${BIN_SUBDIR})

# ping client
add_executable(sfsping sfs_ping.cc)
target_link_libraries(sfsping leil-common)
install(TARGETS sfsping RUNTIME DESTINATION ${BIN_SUBDIR})

# ping server
add_executable(sfspingserv sfs_pingserv.cc)
target_link_libraries(sfspingserv leil-common)
install(TARGETS sfspingserv RUNTIME DESTINATION ${BIN_SUBDIR})

# ping pong fcntl lock test
add_executable(safs_ping_pong ping_pong.cc)
install(TARGETS safs_ping_pong RUNTIME DESTINATION ${BIN_SUBDIR})

# readdir-unlink loop for readdir() testing
add_executable(readdir-unlink-test readdir_unlink_test.cc)
install(TARGETS readdir-unlink-test RUNTIME DESTINATION ${BIN_SUBDIR})

# big_session_metadata_benchmark test for testing sessions with large amount of files open
add_executable(big-session-metadata-benchmark big_session_metadata_benchmark.cc)
install(TARGETS big-session-metadata-benchmark RUNTIME DESTINATION ${BIN_SUBDIR})

# hold-open-files for testing sessions that keep many files open at once
add_executable(hold-open-files hold_open_files.cc)
install(TARGETS hold-open-files RUNTIME DESTINATION ${BIN_SUBDIR})

# create_and_reread_file test for testing some rereads after creating a file
add_executable(create-and-reread-file create_and_reread_file.cc)
install(TARGETS create-and-reread-file RUNTIME DESTINATION ${BIN_SUBDIR})

add_executable(metadata-notifier metadata_notifier.cc)
target_link_libraries(metadata-notifier leil-common)
install(TARGETS metadata-notifier RUNTIME DESTINATION ${BIN_SUBDIR})

if(ENABLE_FOUNDATIONDB)
  # sfs-test-fdb Checks if the expected FDB database is operable
  add_executable(sfs-test-fdb sfs_test_fdb.cc)
  target_link_libraries(sfs-test-fdb slogger fdb)
  install(TARGETS sfs-test-fdb RUNTIME DESTINATION ${BIN_SUBDIR})
endif()

add_library(slow_chunk_scan SHARED slow_chunk_scan.c)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  target_link_libraries(slow_chunk_scan dl)
endif()
install(TARGETS slow_chunk_scan DESTINATION ${LIB_SUBDIR})

# a library which holds a chunkserver's disk scan while a file exists
add_library(hold_chunk_scan SHARED hold_chunk_scan.c)
if(NOT CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  target_link_libraries(hold_chunk_scan dl)
endif()
install(TARGETS hold_chunk_scan DESTINATION ${LIB_SUBDIR})

if(ENABLE_TESTS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  add_library(chunk_read_gate SHARED chunk_read_gate.cc)
  target_link_libraries(chunk_read_gate ${CMAKE_DL_LIBS})
  install(TARGETS chunk_read_gate DESTINATION ${LIB_SUBDIR})
endif()

add_executable(send_wrapped_length_cs_register send_wrapped_length_cs_register.cc)
target_link_libraries(send_wrapped_length_cs_register leil-common)
install(TARGETS send_wrapped_length_cs_register RUNTIME DESTINATION ${BIN_SUBDIR})

add_executable(send_wrapped_length_client_register send_wrapped_length_client_register.cc)
target_link_libraries(send_wrapped_length_client_register leil-common)
install(TARGETS send_wrapped_length_client_register RUNTIME DESTINATION ${BIN_SUBDIR})
