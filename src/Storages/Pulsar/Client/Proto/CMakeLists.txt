protobuf_generate_cpp(datastore_pulsar_proto_sources datastore_pulsar_proto_headers PulsarApi.proto MetadataViews.proto)

add_library(datastore_pulsar_proto ${datastore_pulsar_proto_headers} ${datastore_pulsar_proto_sources})
target_include_directories(datastore_pulsar_proto SYSTEM PUBLIC ${CMAKE_CURRENT_BINARY_DIR})
target_link_libraries(datastore_pulsar_proto PUBLIC ch_contrib::protobuf)
# Ignore warnings while compiling protobuf-generated *.pb.h and *.pb.cpp files.
target_compile_options(datastore_pulsar_proto PRIVATE "-w")
# Disable clang-tidy for protobuf-generated *.pb.h and *.pb.cpp files.
set_target_properties(datastore_pulsar_proto PROPERTIES CXX_CLANG_TIDY "")
