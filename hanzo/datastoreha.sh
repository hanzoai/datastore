#!/bin/sh
# datastoreha — Hanzo Datastore native Quasar HA supervisor & strict PQ ZAP entrypoint.
#
# Runs `hanzo-datastore-ha` against unified `hanzo.ai/ha` Quasar consensus
# (`hanzod` on 127.0.0.1:2379 by default):
#   - Canonical lease key `/hanzo/ha/datastore/writer` (DomainDataDatastore)
#   - Replication-lag promotion gate over `system.replicas` (`DATASTORE_HA_MAX_LAG_SECONDS`)
#   - Monotonic `hanzo_ha_fence` ReplacingMergeTree(epoch) table (rejects stale epochs)
#   - Fail-closed read-only fencing on lease/quorum loss
#   - Strict Post-Quantum ZAP gateway on `:9996` (TLS 1.3 + X25519MLKEM768)
#   - HTTP role/health probes on `:8008` (`/primary`, `/replica`, `/healthz`)
#
# Auto-election defaults to `true` ONLY when running under this supervisor.
set -eu

: "${DATASTORE_NODE_ID:?DATASTORE_NODE_ID is required}"
: "${DATASTORE_ADVERTISE_ADDR:?DATASTORE_ADVERTISE_ADDR is required}"

export DATASTORE_HTTP_ADDR="${DATASTORE_HTTP_ADDR:-http://127.0.0.1:8123}"
export HANZO_HA_ENDPOINTS="${HANZO_HA_ENDPOINTS:-127.0.0.1:2379}"
export HANZO_HA_LEASE_KEY="${HANZO_HA_LEASE_KEY:-/hanzo/ha/datastore/writer}"
export HANZO_HA_LEASE_TTL="${HANZO_HA_LEASE_TTL:-30s}"
export HANZO_HA_RENEW_INTERVAL="${HANZO_HA_RENEW_INTERVAL:-5s}"
export HANZO_HA_DATASTORE_AUTO_ELECT="${HANZO_HA_DATASTORE_AUTO_ELECT:-true}"
export DATASTORE_HA_MAX_LAG_SECONDS="${DATASTORE_HA_MAX_LAG_SECONDS:-5}"
export DATASTORE_HA_FENCE_DB="${DATASTORE_HA_FENCE_DB:-system_ha}"
export DATASTORE_HA_WRITER_PROFILE="${DATASTORE_HA_WRITER_PROFILE:-hanzo_ha_writer}"
export DATASTORE_HA_HEALTH_ADDR="${DATASTORE_HA_HEALTH_ADDR:-:8008}"
export DATASTORE_ZAP_PQ_LISTEN="${DATASTORE_ZAP_PQ_LISTEN:-:9996}"
export DATASTORE_ZAP_BACKEND_ADDR="${DATASTORE_ZAP_BACKEND_ADDR:-127.0.0.1:9999}"
export DATASTORE_ZAP_FENCE_WRITES="${DATASTORE_ZAP_FENCE_WRITES:-true}"

exec "${DATASTORE_HA_BIN:-/usr/local/bin/hanzo-datastore-ha}" "$@"
