#pragma once

#include "config.h"

#if USE_ZAP

#include <Common/Crypto/PurePQTLS.h>
#include <Server/IServer.h>
#include <Poco/Net/SocketAddress.h>
#include <base/types.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace Poco { class Logger; }
namespace Poco::Util { class AbstractConfiguration; }

namespace DB
{

/// Per-RPC / per-connection authentication context resolved before any query or insert executes.
struct ZapAuthContext
{
    String user;
    String password;
    String token;
    String database;
    Poco::Net::SocketAddress peer_address;
    std::optional<PurePQHandshakeInfo> tls_info;
};

/// One typed column slice inside a columnar batch insert RPC.
struct ZapColumnChunk
{
    String name;
    String type;
    String data;
};

/// Columnar batch insert payload (matching hanzo-ds/go and o11y batch ingestion).
struct ZapColumnarBatch
{
    String database;
    String table;
    String format;
    UInt64 row_count = 0;
    std::vector<ZapColumnChunk> columns;
    String payload;
};

/// Result chunk emitted by streaming query execution.
struct ZapQueryChunk
{
    String data;
    bool done = false;
    UInt64 rows_read = 0;
};

/// Pluggable execution backend for ZapServer.
/// Production binds this to ClickHouse/Datastore's native Session::authenticate + executeQuery;
/// unit tests can inject deterministic mock/slow executors to verify concurrency, auth rejection,
/// streaming backpressure, and zero head-of-line blocking.
class IZapExecutor
{
public:
    virtual ~IZapExecutor() = default;

    /// Verifies credentials (Basic, IAM token, or mTLS client cert) and returns the authenticated
    /// username. Throws on invalid or missing credentials (fail-closed).
    virtual String authenticate(const ZapAuthContext & auth) = 0;

    /// Executes a SQL query and returns the formatted result bytes.
    virtual String execQuery(
        const ZapAuthContext & auth,
        const String & sql,
        const String & format) = 0;

    /// Executes a SQL query and streams output chunks via `emit_chunk(chunk, rows_read)`.
    /// Returning false from `emit_chunk` signals cancellation.
    virtual void streamQuery(
        const ZapAuthContext & auth,
        const String & sql,
        const String & format,
        const std::function<bool(String && chunk, UInt64 rows_read)> & emit_chunk,
        const std::atomic<bool> & cancelled) = 0;

    /// Inserts a formatted or columnar batch into `batch.database`.`batch.table`.
    /// Returns the number of rows written.
    virtual UInt64 insertBatch(
        const ZapAuthContext & auth,
        const ZapColumnarBatch & batch) = 0;
};

/// Configuration for the hardened Pure-PQ ZAP server (:9996).
struct ZapServerConfig
{
    PurePQTLSConfig tls;
    /// Number of C++ worker pool threads for offloading query & insert execution off the KJ loop.
    /// 0 selects an automatic bounded default (clamped to [4, 64]).
    size_t worker_threads = 0;
    /// Maximum queued RPC tasks waiting for a worker thread before rejecting fail-closed.
    size_t max_queue_size = 1024;
    /// Require verified credentials, IAM token, or mTLS client cert on every RPC. Default: true.
    bool require_auth = true;
    /// Optional IAM bearer token verifier returning authenticated username (or std::nullopt on reject).
    std::function<std::optional<String>(const String & token)> iam_token_verifier;

    static ZapServerConfig fromConfiguration(const Poco::Util::AbstractConfiguration & config);
};

/// Native Pure-PQ ZAP (Zero-Copy App Proto) data-plane server (:9996).
///
/// Production hardening:
/// - Fail-closed Pure-PQ mTLS 1.3 (ML-KEM-1024 / X25519MLKEM768 + FIPS 204 ML-DSA-65),
///   rejecting P-256 / classical downgrades and plaintext when TLS is configured.
/// - Real per-connection / per-call credential & IAM verification via Session::authenticate
///   (zero hardcoded "default" fallback).
/// - Bounded C++ worker pool offloading execQuery, insert, insertColumnarBatch, openInsertStream,
///   and streamQuery off the single KJ event-loop thread (zero head-of-line blocking).
class ZapServer
{
public:
    ZapServer(IServer & server_, const Poco::Net::SocketAddress & address_);
    ZapServer(IServer & server_, const Poco::Net::SocketAddress & address_, ZapServerConfig config_);
    ZapServer(
        std::shared_ptr<IZapExecutor> executor_,
        const Poco::Net::SocketAddress & address_,
        ZapServerConfig config_);
    ~ZapServer();

    ZapServer(const ZapServer &) = delete;
    ZapServer & operator=(const ZapServer &) = delete;

    /// Starts the bounded worker pool and KJ event loop thread, blocking briefly until bound.
    void start();
    /// Stops accepting new connections, unwinds the KJ event loop, drains the worker pool, and joins.
    void stop();

    UInt16 portNumber() const { return bound_port.load(std::memory_order_acquire); }
    size_t currentConnections() const { return current_connections.load(std::memory_order_acquire); }
    size_t currentThreads() const;
    size_t activeWorkerCount() const;
    const ZapServerConfig & getConfig() const { return config; }

private:
    void run();

    std::shared_ptr<IZapExecutor> executor;
    Poco::Net::SocketAddress address;
    ZapServerConfig config;
    Poco::Logger * log;

    std::thread runtime_thread;
    std::atomic<bool> should_stop{false};
    std::atomic<size_t> current_connections{0};
    std::atomic<UInt16> bound_port{0};

    /// Opaque KJ event-loop + Pure-PQ TLS + bounded worker-pool runtime state.
    struct Runtime;
    std::unique_ptr<Runtime> runtime;
};

}

#endif
