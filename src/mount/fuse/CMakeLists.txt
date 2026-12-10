include_directories(${CMAKE_CURRENT_SOURCE_DIR})
add_subdirectory(sfs_fuselib)

collect_sources(MOUNT_FUSE)

# Ubuntu 22.04 ships libfuse 3.10, which needs the older loop API.
include(CheckSymbolExists)
include(CMakePushCheckState)
cmake_push_check_state(RESET)
set(CMAKE_REQUIRED_INCLUDES ${FUSE3_INCLUDE_DIR})
set(CMAKE_REQUIRED_DEFINITIONS -DFUSE_USE_VERSION=312)
set(CMAKE_REQUIRED_LIBRARIES ${FUSE3_LIBRARY})
check_symbol_exists(fuse_loop_cfg_set_max_threads "fuse_lowlevel.h" LEIL_MOUNT_HAS_FUSE_LOOP_CONFIG)
cmake_pop_check_state()
if(LEIL_MOUNT_HAS_FUSE_LOOP_CONFIG)
  set(LEIL_MOUNT_FUSE_USE_VERSION 312)
else()
  set(LEIL_MOUNT_FUSE_USE_VERSION 30)
endif()

add_executable(leil-mount ${MOUNT_FUSE_MAIN} ${MOUNT_FUSE_SOURCES})
target_link_libraries(leil-mount mount leil-common sfs_fuselib ${FUSE3_LIBRARY})
target_include_directories(leil-mount PRIVATE ${FUSE3_INCLUDE_DIR})
target_compile_definitions(leil-mount PRIVATE
  "-DAPPNAME=leil-mount" "-DAPPNAME_LEGACY=sfsmount"
  "-DCFGNAME=leil-mount" "-DCFGNAME_LEGACY=sfsmount"
  -DAPP_EXAMPLES_DIRECTORY="${CLIENT_EXAMPLES_SUBDIR}" ${FUSE3_CFLAGS_OTHER}
  "-DFUSE_USE_VERSION=${LEIL_MOUNT_FUSE_USE_VERSION}")
install(TARGETS leil-mount RUNTIME DESTINATION ${BIN_SUBDIR} COMPONENT client)

add_custom_target(sfsmount-symlink ALL
  COMMAND ln -sf leil-mount sfsmount
  WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}
  DEPENDS leil-mount)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/sfsmount DESTINATION ${BIN_SUBDIR} COMPONENT client)

