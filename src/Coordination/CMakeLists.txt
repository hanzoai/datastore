# Native Lux consensus (Quasar) coordination for Hanzo Datastore HA.
# Enabled by default when LUXCONSENSUS_DIR is provided (graceful opt-in when absent).
option(ENABLE_QUASAR_COORDINATION "Enable native Lux Quasar consensus coordination for Datastore HA" ON)

if (ENABLE_QUASAR_COORDINATION AND ENABLE_EXAMPLES AND LUXCONSENSUS_DIR)
    add_subdirectory(examples)
endif()
