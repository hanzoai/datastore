include("${Datastore_SOURCE_DIR}/cmake/dbms_glob_sources.cmake")

# The parser of XML: the replacement of `expat`.
# It depends only on the headers from `base` and on the header-only parts of `src/Common`,
# so the libraries from `base` (`Poco::XML`) can link with it.
add_headers_and_sources(datastore_xml .)

add_library(datastore_xml ${datastore_xml_headers} ${datastore_xml_sources})
target_include_directories(datastore_xml
    PUBLIC
        "${Datastore_SOURCE_DIR}/src"
    PRIVATE
        "${Datastore_SOURCE_DIR}/base")

if (ENABLE_FUZZING)
    add_subdirectory (fuzzers)
endif ()
