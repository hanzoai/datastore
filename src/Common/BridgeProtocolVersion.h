#pragma once

#include <cstddef>

namespace DB
{

// Version of protocol between datastore-server and datastore-xdbc-bridge. Increment if you change it in a non-compatible way.
static constexpr size_t XDBC_BRIDGE_PROTOCOL_VERSION = 1;

}
