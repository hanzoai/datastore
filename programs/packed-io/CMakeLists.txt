set (DATASTORE_PACKED_IO_SOURCES PackedIO.cpp)

set (DATASTORE_PACKED_IO_LINK
    PRIVATE
        boost::program_options
        dbms
)

datastore_program_add(packed-io)
