include("${Datastore_SOURCE_DIR}/cmake/dbms_glob_sources.cmake")

# The implementation of LZMA, LZMA2 and the `.xz` format.
# It depends only on the headers from `base`, so the third-party libraries can link with it.
add_headers_and_sources(datastore_lzma .)
add_headers_and_sources(datastore_lzma compat)

add_library(datastore_lzma ${datastore_lzma_headers} ${datastore_lzma_sources})
target_include_directories(datastore_lzma
    PRIVATE
        "${Datastore_SOURCE_DIR}/src"
        "${Datastore_SOURCE_DIR}/base"
        "${CMAKE_CURRENT_SOURCE_DIR}/compat")

# The API of liblzma for the third-party libraries written in C: `libarchive` and Boost.Iostreams in `avro`.
add_library(datastore_lzma_compat INTERFACE)
target_include_directories(datastore_lzma_compat SYSTEM INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/compat")
target_link_libraries(datastore_lzma_compat INTERFACE datastore_lzma)
