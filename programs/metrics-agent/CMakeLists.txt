# A small standalone monitoring agent: collects `AsynchronousMetrics` and sends them to Datastore over HTTP(S).
# It is a separate binary (not a part of the `datastore` multi-tool) and is built only on request:
#     ninja datastore-metrics-agent
#
# It links only `datastore_common_io`, and the linker takes from it only the objects that are used
# (about a hundred, starting from `AsynchronousMetrics.cpp`), so the binary stays small.

datastore_add_executable (datastore-metrics-agent MetricsAgent.cpp)
target_link_libraries (datastore-metrics-agent PRIVATE datastore_common_io ch_contrib::zstd)
set_target_properties (datastore-metrics-agent PROPERTIES
    EXCLUDE_FROM_ALL TRUE
    # wasmtime is a dependency of `datastore_common_io`, but no wasmtime objects are linked, see `contrib/wasmtime-cmake`.
    DATASTORE_WITHOUT_WASMTIME TRUE
    RUNTIME_OUTPUT_DIRECTORY ..)
