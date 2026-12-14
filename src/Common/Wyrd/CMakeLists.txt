file (GLOB wyrd_sources CONFIGURE_DEPENDS Facade/*.cpp Testing/*.cpp Strategies/Random.cpp)

add_library (datastore_wyrd ${wyrd_sources})
target_link_libraries (datastore_wyrd PUBLIC datastore_common_io)

if (ENABLE_TESTS)
    file (GLOB strategy_sources CONFIGURE_DEPENDS Strategies/Mode.cpp Strategies/*/*.cpp)

    add_library (datastore_wyrd_enabled ${wyrd_sources} ${strategy_sources})
    target_compile_definitions (datastore_wyrd_enabled PUBLIC WYRD_ENABLED=1)
    target_compile_options (datastore_wyrd_enabled PUBLIC $<TARGET_PROPERTY:unit_tests_dbms,COMPILE_OPTIONS>)
    target_link_libraries (datastore_wyrd_enabled PUBLIC datastore_common_io ch_contrib::gtest)

    function (datastore_add_wyrd_tests)
        file (GLOB sources CONFIGURE_DEPENDS ${ARGN})
        foreach (source ${sources})
            cmake_path (NORMAL_PATH source)
            set_property (GLOBAL APPEND PROPERTY DATASTORE_WYRD_TESTS_SOURCES ${source})
        endforeach ()
    endfunction ()

    datastore_add_wyrd_tests (tests/gtest_wyrd*.cpp)
endif ()
