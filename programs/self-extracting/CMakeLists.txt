
# Use the native-build pre_compressor only when actually cross-compiling (host != target).
# This must match the native-build guard in the root CMakeLists.txt: a native musl
# host build (host == target) does not produce a native/ subtree, and its own
# statically-linked pre_compressor runs on the host.
if (NOT(
        CMAKE_HOST_SYSTEM_NAME STREQUAL CMAKE_SYSTEM_NAME
        AND CMAKE_HOST_SYSTEM_PROCESSOR STREQUAL CMAKE_SYSTEM_PROCESSOR
    )
)
    set (COMPRESSOR "${PROJECT_BINARY_DIR}/native/utils/self-extracting-executable/pre_compressor")
    set (DECOMPRESSOR "--decompressor=${PROJECT_BINARY_DIR}/utils/self-extracting-executable/decompressor${CMAKE_EXECUTABLE_SUFFIX}")
else ()
    set (COMPRESSOR "${PROJECT_BINARY_DIR}/utils/self-extracting-executable/compressor")
endif ()

set(self_extracting_deps)

# The self-extracting executable has the name of the program, with the suffix of executables (`.exe` on Windows):
# it runs the program under its own name.
add_custom_target (datastore-self-extracting ALL
    ${CMAKE_COMMAND} -E remove datastore${CMAKE_EXECUTABLE_SUFFIX}
    COMMAND ${COMPRESSOR} ${DECOMPRESSOR} datastore${CMAKE_EXECUTABLE_SUFFIX} ../datastore${CMAKE_EXECUTABLE_SUFFIX}
    DEPENDS datastore compressor
)
list(APPEND self_extracting_deps datastore-self-extracting)

# There is no stripped binary on Windows: the `datastore-stripped` target does not know about `datastore.exe`.
if (BUILD_STRIPPED_BINARY AND NOT OS_WINDOWS)
    add_custom_target (datastore-self-extracting-stripped ALL
        ${CMAKE_COMMAND} -E remove datastore-stripped
        COMMAND ${COMPRESSOR} ${DECOMPRESSOR} datastore-stripped ../datastore-stripped
        DEPENDS datastore-stripped compressor
    )
    list(APPEND self_extracting_deps datastore-self-extracting-stripped)
endif()

if (BUILD_STANDALONE_KEEPER)
    add_custom_target (self-extracting-keeper ALL
        ${CMAKE_COMMAND} -E remove datastore-keeper
        COMMAND ${COMPRESSOR} ${DECOMPRESSOR} datastore-keeper ../datastore-keeper
        DEPENDS compressor datastore-keeper
    )
    list(APPEND self_extracting_deps self-extracting-keeper)
endif()

add_custom_target (self-extracting ALL
    DEPENDS ${self_extracting_deps}
)
