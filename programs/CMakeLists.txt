add_compile_options("$<$<OR:$<COMPILE_LANGUAGE:C>,$<COMPILE_LANGUAGE:CXX>>:${COVERAGE_FLAGS}>")

if (USE_CLANG_TIDY)
    set (CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_PATH}")
endif ()

include(${Datastore_SOURCE_DIR}/cmake/split_debug_symbols.cmake)

# The `datastore` binary is a multi purpose tool that contains multiple execution modes (client, server, etc.),
# So client/server/... is just a symlink to `datastore` binary.
#
# But, there are several components that requires extra libraries, like keeper
# requires NuRaft, that regular binary does not requires, so you can disable
# compilation of this components.
#
# If you do not know what modes you need, turn then all.
option (ENABLE_DATASTORE_ALL "Enable all Datastore modes by default" ON)

# https://presentations.hanzo.ai/matemarketing_2020/
option (ENABLE_DATASTORE_GIT_IMPORT "A tool to analyze Git repositories" ${ENABLE_DATASTORE_ALL})

# Three tools that are POSIX system administration and nothing else: `su` sets the user and group
# ids and reads `/etc/passwd`, `docker-init` does the same plus `/etc/group`, and `install` creates
# hard links and changes ownership. None has a Windows counterpart worth writing - the port there
# covers `datastore-client` and `datastore-local`, which are not installed by `datastore install`.
#
# The server is *not* in this list: `datastore-local` links `datastore-server-lib`, so it has to
# build regardless. The `server` mode itself cannot run on Windows (its startup goes through
# `BaseDaemon`, which needs POSIX signals and `fork`), so `main.cpp` rejects it with a clear
# message and the `datastore-server` alias is not installed there.
option (ENABLE_DATASTORE_INSTALL "Install Datastore without .deb/.rpm/.tgz packages" ${ENABLE_DATASTORE_ALL})
option (ENABLE_DATASTORE_SU "A tool similar to 'su'" ${ENABLE_DATASTORE_ALL})
option (ENABLE_DATASTORE_DOCKER_INIT "Entrypoint for the official Docker image" ${ENABLE_DATASTORE_ALL})

if (OS_WINDOWS)
    set (ENABLE_DATASTORE_INSTALL OFF)
    set (ENABLE_DATASTORE_SU OFF)
    set (ENABLE_DATASTORE_DOCKER_INIT OFF)
endif ()

option (ENABLE_DATASTORE_KEEPER "Datastore alternative to ZooKeeper" ${ENABLE_DATASTORE_ALL})

option (ENABLE_DATASTORE_KEEPER_CONVERTER "Util allows to convert ZooKeeper logs and snapshots into datastore-keeper snapshot" ${ENABLE_DATASTORE_ALL})

option (ENABLE_DATASTORE_KEEPER_CLIENT "Datastore Keeper Client" ${ENABLE_DATASTORE_ALL})

if (NOT ENABLE_NURAFT)
    # RECONFIGURE_MESSAGE_LEVEL should not be used here,
    # since ENABLE_NURAFT is set to OFF for FreeBSD and Darwin.
    message (STATUS "datastore-keeper and datastore-keeper-converter will not be built (lack of NuRaft)")
    set(ENABLE_DATASTORE_KEEPER OFF)
    set(ENABLE_DATASTORE_KEEPER_CONVERTER OFF)
endif()

message(STATUS "Datastore extra components:")

if (ENABLE_DATASTORE_SELF_EXTRACTING)
    message(STATUS "Self-extracting executable: ON")
else()
    message(STATUS "Self-extracting executable: OFF")
endif()

if (ENABLE_DATASTORE_KEEPER_CONVERTER AND NOT OS_WINDOWS)
    message(STATUS "Datastore keeper-converter mode: ON")
else()
    message(STATUS "Datastore keeper-converter mode: OFF")
endif()

if (ENABLE_DATASTORE_KEEPER)
    message(STATUS "Datastore Keeper: ON")
else()
    message(STATUS "Datastore Keeper: OFF")
endif()

if (ENABLE_DATASTORE_KEEPER_CLIENT AND NOT OS_WINDOWS)
    message(STATUS "Datastore keeper-client mode: ON")
else()
    message(STATUS "Datastore keeper-client mode: OFF")
endif()

configure_file (config_tools.h.in ${CONFIG_INCLUDE_PATH}/config_tools.h)

macro(datastore_target_link_split_lib target name)
    target_link_libraries(${target} PRIVATE datastore-${name}-lib)
endmacro()

macro(datastore_program_add_library name)
    string(TOUPPER ${name} name_uc)
    string(REPLACE "-" "_" name_uc ${name_uc})

    # Some dark magic
    set(DATASTORE_${name_uc}_SOURCES ${DATASTORE_${name_uc}_SOURCES} PARENT_SCOPE)
    set(DATASTORE_${name_uc}_LINK ${DATASTORE_${name_uc}_LINK} PARENT_SCOPE)
    set(DATASTORE_${name_uc}_INCLUDE ${DATASTORE_${name_uc}_INCLUDE} PARENT_SCOPE)

    add_library(datastore-${name}-lib ${DATASTORE_${name_uc}_SOURCES})

    set(_link ${DATASTORE_${name_uc}_LINK}) # can't use ${} in if()
    if(_link)
        target_link_libraries(datastore-${name}-lib PRIVATE ${DATASTORE_${name_uc}_LINK})
    endif()

    target_include_directories (datastore-${name}-lib PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    set(_include ${DATASTORE_${name_uc}_INCLUDE}) # can't use ${} in if()
    if (_include)
        target_include_directories(datastore-${name}-lib ${DATASTORE_${name_uc}_INCLUDE})
    endif()
endmacro()

macro(datastore_program_add name)
    datastore_program_add_library(${name})
endmacro()

add_subdirectory (benchmark)
add_subdirectory (check-marks)
add_subdirectory (checksum-for-compressed-block)
add_subdirectory (client)
add_subdirectory (compressor)
add_subdirectory (disks)
if (ENABLE_DATASTORE_DOCKER_INIT)
    add_subdirectory (docker-init)
endif ()
add_subdirectory (extract-from-config)
add_subdirectory (format)
add_subdirectory (git-import)
if (ENABLE_DATASTORE_INSTALL)
    add_subdirectory (install)
endif ()
add_subdirectory (keeper-bench)
add_subdirectory (keeper-data-dumper)
add_subdirectory (keeper-utils)
add_subdirectory (local)
if (OS_LINUX)
    add_subdirectory (metrics-agent)
endif()
add_subdirectory (obfuscator)
add_subdirectory (oom-canary)
add_subdirectory (packed-io)
add_subdirectory (server)
add_subdirectory (static-files-disk-uploader)
if (ENABLE_DATASTORE_SU)
    add_subdirectory (su)
endif ()
add_subdirectory (zookeeper-dump-tree)
add_subdirectory (zookeeper-remove-by-list)
if (ENABLE_DATASTORE_KEEPER_CONVERTER)
    add_subdirectory (keeper-converter)
endif()

if (ENABLE_DATASTORE_KEEPER_CLIENT)
    add_subdirectory (keeper-client)
endif()

if (ENABLE_DATASTORE_KEEPER)
    add_subdirectory (keeper)
endif()

if (ENABLE_DATASTORE_SELF_EXTRACTING AND NOT ENABLE_DUMMY_LAUNCHERS)
    add_subdirectory (self-extracting)
endif ()

datastore_add_executable (datastore main.cpp)

# A library that prevents usage of several functions from libc.
# With musl, every executable already has it: see cmake/linux/default_libs.cmake.
if (ARCH_AMD64 AND OS_LINUX AND NOT OS_ANDROID AND NOT USE_MUSL)
    set (HARMFUL_LIB harmful)
endif ()

target_link_libraries (datastore PRIVATE datastore_common_io ${HARMFUL_LIB})
target_include_directories (datastore PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# Place the functions that run at startup next to each other, in the order of their first execution. With a cold
# page cache, the startup then reads a small contiguous part of the code instead of faulting in pages all over it.
# The link of the binary traces the functions that it executes at startup and in a few common queries, and links it
# again in their order (`utils/startup-symbol-order/link.py`), so the build must be able to run the binary.
# The release builds of CI enable it: with ThinLTO, the second link takes the native objects from the cache.
option (ENABLE_STARTUP_SYMBOL_ORDER_TRACING "Trace the functions that run at startup and place them next to each other" OFF)
if (ENABLE_STARTUP_SYMBOL_ORDER_TRACING)
    if (NOT OS_LINUX OR NOT CMAKE_HOST_SYSTEM_NAME STREQUAL CMAKE_SYSTEM_NAME OR NOT CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL CMAKE_SYSTEM_PROCESSOR)
        message (FATAL_ERROR "ENABLE_STARTUP_SYMBOL_ORDER_TRACING runs the binary during the link, which needs a build for Linux on the platform that it is for")
    endif ()
    set (STARTUP_SYMBOL_ORDER_FILE "${CMAKE_CURRENT_BINARY_DIR}/startup_symbol_order.txt")
    set (STARTUP_SYMBOL_ORDER_DIR "${Datastore_SOURCE_DIR}/utils/startup-symbol-order")
    set_property (TARGET datastore PROPERTY CXX_LINKER_LAUNCHER "${STARTUP_SYMBOL_ORDER_DIR}/link.py" "${STARTUP_SYMBOL_ORDER_FILE}")
    target_link_options (datastore PRIVATE
        "LINKER:--symbol-ordering-file=${STARTUP_SYMBOL_ORDER_FILE}"
        "LINKER:--no-warn-symbol-ordering")
    set_property (TARGET datastore APPEND PROPERTY LINK_DEPENDS
        "${STARTUP_SYMBOL_ORDER_DIR}/link.py" "${STARTUP_SYMBOL_ORDER_DIR}/generate.py" "${STARTUP_SYMBOL_ORDER_DIR}/first_execution.py")
    # `link.py` writes the list during the link: declare it as an output of the link, not as an input.
    add_custom_command (TARGET datastore POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E true
        BYPRODUCTS "${STARTUP_SYMBOL_ORDER_FILE}"
        VERBATIM)
endif ()

# Start `.text` at a multiple of 2 MiB, so that a change of the size of the read-only data in front of it
# does not move the code relative to the 2 MiB boundaries (see `text_alignment.ld`).
# The linker script relies on `lld`. Sanitizer and coverage builds are not used to measure performance.
if (OS_LINUX AND (ARCH_AMD64 OR ARCH_AARCH64) AND LINKER_IS_LLD AND NOT SANITIZE AND NOT SANITIZE_COVERAGE AND NOT WITH_COVERAGE)
    target_sources (datastore PRIVATE text_alignment.S)
    target_link_options (datastore PRIVATE "LINKER:-T,${CMAKE_CURRENT_SOURCE_DIR}/text_alignment.ld")
    set_property (TARGET datastore APPEND PROPERTY LINK_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/text_alignment.ld")
endif ()

if (ENABLE_DATASTORE_KEEPER)
    datastore_target_link_split_lib(datastore keeper)
endif()
if (ENABLE_DATASTORE_KEEPER_CONVERTER)
    datastore_target_link_split_lib(datastore keeper-converter)
endif()
if (ENABLE_DATASTORE_KEEPER_CLIENT)
    datastore_target_link_split_lib(datastore keeper-client)
endif()
if (ENABLE_DATASTORE_INSTALL)
    datastore_target_link_split_lib(datastore install)
endif ()

macro(datastore_program_alias alias)
    if (NOT OS_WINDOWS)
        message(STATUS "Adding alias ${alias}")
        add_custom_command (TARGET datastore POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink datastore ${alias})
    endif ()
endmacro()

set (DATASTORE_BUNDLE)
function(datastore_program_link name lib_name)
    datastore_target_link_split_lib(datastore ${lib_name})
    # On Windows the symlink aliases are skipped: a symlink to bare `datastore` does not resolve
    # (the binary is `datastore.exe`), and an extensionless file is not executable there anyway.
    # The Windows entry points are `datastore.exe <mode>`, or a copy of the binary named
    # `datastore-<mode>.exe` - `main.cpp` reads the mode from `argv[0]` with the directory and
    # the `.exe` suffix stripped.
    if (NOT OS_WINDOWS)
        add_custom_command (TARGET datastore POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink datastore ${name})
    endif ()

    foreach(alias ${ARGN})
        datastore_program_alias(${alias})
    endforeach()
endfunction()

if (ENABLE_DATASTORE_SELF_EXTRACTING)
    list(APPEND DATASTORE_BUNDLE self-extracting)
endif ()

datastore_program_link(datastore-benchmark benchmark)
datastore_program_link(datastore-check-marks check-marks)
datastore_program_link(datastore-checksum-for-compressed-block checksum-for-compressed-block)
datastore_program_link(datastore-client client chc)
datastore_program_link(datastore-compressor compressor)
datastore_program_link(datastore-disks disks)
if (ENABLE_DATASTORE_DOCKER_INIT)
    datastore_program_link(datastore-docker-init docker-init)
endif ()
datastore_program_link(datastore-extract-from-config extract-from-config)
datastore_program_link(datastore-format format)
if (NOT OS_WINDOWS)
    datastore_program_link(datastore-git-import git-import)
endif ()
datastore_program_link(datastore-local local chl ch)
datastore_program_link(datastore-obfuscator obfuscator)
datastore_program_link(datastore-oom-canary oom-canary)
datastore_program_link(datastore-packed-io packed-io)
if (OS_WINDOWS)
    # The server does not run on Windows (see the comment at the top of this file), so only link
    # `datastore-server-lib` (`datastore-local` needs it) without creating the alias.
    datastore_target_link_split_lib(datastore server)
else ()
    datastore_program_link(datastore-server server)
endif ()
datastore_program_link(datastore-static-files-disk-uploader static-files-disk-uploader)
if (ENABLE_DATASTORE_SU)
    datastore_program_link(datastore-su su)
endif ()
datastore_program_link(datastore-zookeeper-dump-tree zookeeper-dump-tree)
datastore_program_link(datastore-zookeeper-remove-by-list zookeeper-remove-by-list)

if (TARGET ch_contrib::nuraft)
    datastore_program_link(datastore-keeper-data-dumper keeper-data-dumper)
    datastore_program_link(datastore-keeper-utils keeper-utils)
endif ()

if (TARGET ch_contrib::rapidjson AND TARGET ch_contrib::nuraft)
    datastore_program_link(datastore-keeper-bench keeper-bench)
endif ()

if (ENABLE_DATASTORE_KEEPER)
    # `Keeper` uses `BaseDaemon` and cannot run on Windows. Keep building its libraries when needed,
    # but do not create the multi-call `datastore-keeper` alias there.
    if (NOT BUILD_STANDALONE_KEEPER AND NOT OS_WINDOWS)
        add_custom_command (TARGET datastore POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink datastore datastore-keeper)
    endif()

    # otherwise we don't build keeper
    if (BUILD_STANDALONE_KEEPER)
        list(APPEND DATASTORE_BUNDLE datastore-keeper)
    endif()
endif ()
if (ENABLE_DATASTORE_KEEPER_CONVERTER AND NOT OS_WINDOWS)
    add_custom_command (TARGET datastore POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink datastore datastore-keeper-converter)
endif ()
if (ENABLE_DATASTORE_KEEPER_CLIENT AND NOT OS_WINDOWS)
    if (NOT BUILD_STANDALONE_KEEPER)
        add_custom_command (TARGET datastore POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink datastore datastore-keeper-client)
    endif ()
endif ()

add_custom_target (datastore-bundle ALL DEPENDS ${DATASTORE_BUNDLE})

if (USE_BINARY_HASH)
    add_dependencies(datastore hash-binary)
    # The section for the hash is reserved at link time and filled in place by `hash-binary --write-section`.
    target_sources(datastore PRIVATE binary_hash_section.S)

    # When cross-compiling, use the native-built hash-binary; otherwise use the regular build output
    if (CMAKE_CROSSCOMPILING)
        set(HASH_BINARY_PATH "${PROJECT_BINARY_DIR}/native/utils/hash-binary/hash-binary")
    else()
        set(HASH_BINARY_PATH "$<TARGET_FILE:hash-binary>")
    endif()

    add_custom_command(TARGET datastore POST_BUILD
        COMMAND ${HASH_BINARY_PATH} --write-section datastore > hash 2> /dev/null
        COMMENT "Writing hash of datastore binary to section '.datastore.hash'" VERBATIM)

    if (NOT CMAKE_CROSSCOMPILING)
        add_custom_command(TARGET datastore POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E echo "Verifying hash-binary utility matches datastore hash-binary..."
            COMMAND sh -c "./datastore hash-binary > hash.verify && diff -u hash hash.verify || (echo 'ERROR: hash-binary utility output does not match datastore hash-binary' && exit 1)"
            COMMAND ${CMAKE_COMMAND} -E rm hash.verify
            COMMENT "Verifying hash-binary output matches datastore hash-binary" VERBATIM)
    endif()
endif()

if (CHECK_LARGE_OBJECT_SIZES)
    add_custom_command(TARGET datastore POST_BUILD
        COMMAND "${CMAKE_SOURCE_DIR}/utils/check-large-objects.sh" "${CMAKE_BINARY_DIR}")
endif ()

if (SPLIT_DEBUG_SYMBOLS)
    datastore_split_debug_symbols(TARGET datastore DESTINATION_DIR ${CMAKE_CURRENT_BINARY_DIR}/${SPLIT_DEBUG_SYMBOLS_DIR} BINARY_PATH datastore)
endif()

if (BUILD_STRIPPED_BINARY)
    add_custom_target(datastore-stripped ALL
        COMMAND "${STRIP_PATH}" -o "${CMAKE_CURRENT_BINARY_DIR}/datastore-stripped" --strip-debug --remove-section=.comment --remove-section=.note "${CMAKE_CURRENT_BINARY_DIR}/datastore"
        DEPENDS datastore
        COMMENT "Stripping datastore binary" VERBATIM)
endif()

if (ENABLE_TESTS)
    set (DATASTORE_UNIT_TESTS_TARGETS unit_tests_dbms unit_tests_wyrd)
    add_custom_target (datastore-tests ALL DEPENDS ${DATASTORE_UNIT_TESTS_TARGETS})
    add_dependencies(datastore-bundle datastore-tests)
endif()

# FIXME: This should be at the end, to avoid using symbols from chdig if there
# are the same in one of contribs (the problem was with lz4)
if (TARGET ch_rust::chdig)
    target_link_libraries (datastore PRIVATE ch_rust::chdig)

    datastore_program_alias(datastore-chdig)
    datastore_program_alias(chdig)
endif ()
