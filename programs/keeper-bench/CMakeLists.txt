if (NOT TARGET ch_contrib::rapidjson OR NOT TARGET ch_contrib::nuraft)
    message (STATUS "Not building keeper-bench because RapidJSON or NuRaft is disabled")
    return()
endif ()

set (DATASTORE_KEEPER_BENCH_SOURCES
    GeneratedRunner.cpp
    Generator.cpp
    KeeperBench.cpp
    LogRunner.cpp
    NodesSetup.cpp
    PathSet.cpp
    RunnerCommon.cpp
    Stats.cpp
    StorageRunner.cpp
)

set (DATASTORE_KEEPER_BENCH_LINK
    PRIVATE
        dbms
        datastore_functions
        ch_contrib::rapidjson
)

datastore_program_add(keeper-bench)
