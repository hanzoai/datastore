#include <Server/ZapServer.h>

#if USE_ZAP

#include <Server/ZapPQTlsStream.h>
#include <Server/datastore.zap.h>

#include <Access/Credentials.h>
#include <Common/Crypto/PurePQTLS.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <Common/quoteString.h>
#include <Common/setThreadName.h>
#include <IO/Progress.h>
#include <IO/ReadBufferFromString.h>
#include <IO/WriteBuffer.h>
#include <IO/WriteBufferFromString.h>
#include <Interpreters/ClientInfo.h>
#include <Interpreters/Context.h>
#include <Interpreters/Session.h>
#include <Interpreters/executeQuery.h>
#include <Poco/Util/AbstractConfiguration.h>
#include <base/types.h>

#if USE_SSL
#    include <Common/Crypto/X509Certificate.h>
#endif

#include <kj/async-io.h>
#include <kj/async.h>
#include <kj/debug.h>
#include <kj/memory.h>
#include <zap/capability.h>
#include <zap/rpc-twoparty.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace DB
{

namespace ErrorCodes
{
    extern const int AUTHENTICATION_FAILED;
    extern const int BAD_ARGUMENTS;
    extern const int QUERY_WAS_CANCELLED;
    extern const int TOO_MANY_SIMULTANEOUS_QUERIES;
}

ZapServerConfig ZapServerConfig::fromConfiguration(const Poco::Util::AbstractConfiguration & config)
{
    ZapServerConfig out;

    const String tls_prefix = config.has("zap_tls")
        ? "zap_tls"
        : (config.has("zap.tls") ? "zap.tls" : "");

    if (!tls_prefix.empty())
    {
        out.tls.cert_file = config.getString(tls_prefix + ".cert_file", config.getString(tls_prefix + ".certificateFile", ""));
        out.tls.key_file = config.getString(tls_prefix + ".key_file", config.getString(tls_prefix + ".privateKeyFile", ""));
        out.tls.ca_file = config.getString(tls_prefix + ".ca_file", config.getString(tls_prefix + ".caConfig", ""));
        out.tls.groups_override = config.getString(tls_prefix + ".groups", "");
        out.tls.sigalgs_override = config.getString(tls_prefix + ".sigalgs", "");
        out.tls.pure_pq = config.getBool(tls_prefix + ".pure_pq", true);
        out.tls.require_client_cert = config.getBool(tls_prefix + ".require_client_cert", true);
        const bool has_material = !out.tls.cert_file.empty() || !out.tls.key_file.empty() || !out.tls.ca_file.empty();
        out.tls.enabled = config.getBool(tls_prefix + ".enabled", has_material);
    }

    if (config.has("zap"))
    {
        out.worker_threads = config.getUInt64("zap.worker_threads", config.getUInt64("zap.max_workers", 0));
        out.max_queue_size = config.getUInt64("zap.max_queue_size", 1024);
        out.require_auth = config.getBool("zap.require_auth", true);
    }

    return out;
}

namespace
{

/// Bounded C++ worker pool offloading all query/insert execution off the single KJ event-loop thread.
class ZapWorkerPool
{
public:
    ZapWorkerPool(size_t num_workers, size_t max_queue_size_)
        : max_queue_size(std::max<size_t>(1, max_queue_size_))
    {
        const size_t n = num_workers > 0
            ? num_workers
            : std::clamp<size_t>(std::thread::hardware_concurrency(), 4, 64);

        workers.reserve(n);
        for (size_t i = 0; i < n; ++i)
        {
            workers.emplace_back([this] { workerLoop(); });
        }
    }

    ~ZapWorkerPool() { shutdown(); }

    bool trySubmit(std::function<void()> task)
    {
        {
            std::lock_guard lock(mu);
            if (stopping || queue.size() >= max_queue_size)
                return false;
            queue.push_back(std::move(task));
        }
        cv.notify_one();
        return true;
    }

    void shutdown()
    {
        {
            std::lock_guard lock(mu);
            if (stopping)
                return;
            stopping = true;
        }
        cv.notify_all();
        for (auto & t : workers)
        {
            if (t.joinable())
                t.join();
        }
        workers.clear();
    }

    size_t threadCount() const { return workers.size(); }
    size_t activeCount() const { return active_workers.load(std::memory_order_relaxed); }

private:
    void workerLoop()
    {
        DB::setThreadName("ZapWorker");
        while (true)
        {
            std::function<void()> task;
            {
                std::unique_lock lock(mu);
                cv.wait(lock, [this] { return stopping || !queue.empty(); });
                if (queue.empty())
                    break;
                task = std::move(queue.front());
                queue.pop_front();
            }
            active_workers.fetch_add(1, std::memory_order_relaxed);
            try
            {
                task();
            }
            catch (...)
            {
            }
            active_workers.fetch_sub(1, std::memory_order_relaxed);
        }
    }

    size_t max_queue_size;
    std::mutex mu;
    std::condition_variable cv;
    std::deque<std::function<void()>> queue;
    bool stopping = false;
    std::vector<std::thread> workers;
    std::atomic<size_t> active_workers{0};
};

/// WriteBuffer that streams output chunks directly into a bounded callback with cancellation.
class StreamingCallbackWriteBuffer final : public WriteBuffer
{
public:
    StreamingCallbackWriteBuffer(
        std::function<bool(String &&, UInt64)> emit_,
        const std::atomic<bool> & cancelled_,
        const std::atomic<UInt64> & rows_read_,
        size_t chunk_bytes = 64 * 1024)
        : WriteBuffer(nullptr, 0)
        , emit(std::move(emit_))
        , cancelled(cancelled_)
        , rows_read(rows_read_)
        , buf(chunk_bytes)
    {
        set(buf.data(), buf.size());
    }

    ~StreamingCallbackWriteBuffer() override
    {
        try
        {
            finalize();
        }
        catch (...)
        {
        }
    }

    void nextImpl() override
    {
        if (cancelled.load(std::memory_order_acquire))
            throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "ZAP streaming query cancelled by client");

        const size_t n = offset();
        if (n == 0)
            return;

        String chunk(working_buffer.begin(), n);
        if (!emit(std::move(chunk), rows_read.load(std::memory_order_relaxed)))
            throw Exception(ErrorCodes::QUERY_WAS_CANCELLED, "ZAP streaming query cancelled by consumer");
    }

private:
    std::function<bool(String &&, UInt64)> emit;
    const std::atomic<bool> & cancelled;
    const std::atomic<UInt64> & rows_read;
    std::vector<char> buf;
};

/// Production IZapExecutor backed by ClickHouse/Datastore's native Session::authenticate + executeQuery.
class DefaultZapExecutor final : public IZapExecutor
{
public:
    DefaultZapExecutor(
        IServer & server_,
        Poco::Net::SocketAddress local_address_,
        bool require_auth_,
        std::function<std::optional<String>(const String &)> iam_token_verifier_)
        : server(server_)
        , local_address(std::move(local_address_))
        , require_auth(require_auth_)
        , iam_token_verifier(std::move(iam_token_verifier_))
    {
    }

    String authenticate(const ZapAuthContext & auth) override
    {
        Session session(server.context(), ClientInfo::Interface::TCP, /*is_secure=*/auth.tls_info.has_value());
        return authenticateSession(session, auth);
    }

    String execQuery(const ZapAuthContext & auth, const String & sql, const String & format) override
    {
        Session session(server.context(), ClientInfo::Interface::TCP, /*is_secure=*/auth.tls_info.has_value());
        authenticateSession(session, auth);
        session.makeSessionContext();
        ContextMutablePtr context = session.makeQueryContext();

        if (!auth.database.empty())
            context->setCurrentDatabase(auth.database);
        if (!format.empty())
            context->setDefaultFormat(format);

        ReadBufferFromString istr(sql);
        WriteBufferFromOwnString ostr;
        executeQuery(istr, ostr, context, {});
        return ostr.str();
    }

    void streamQuery(
        const ZapAuthContext & auth,
        const String & sql,
        const String & format,
        const std::function<bool(String && chunk, UInt64 rows_read)> & emit_chunk,
        const std::atomic<bool> & cancelled) override
    {
        Session session(server.context(), ClientInfo::Interface::TCP, /*is_secure=*/auth.tls_info.has_value());
        authenticateSession(session, auth);
        session.makeSessionContext();
        ContextMutablePtr context = session.makeQueryContext();

        if (!auth.database.empty())
            context->setCurrentDatabase(auth.database);
        if (!format.empty())
            context->setDefaultFormat(format);

        std::atomic<UInt64> rows_read{0};
        context->setProgressCallback([&rows_read](const Progress & progress)
        {
            rows_read.fetch_add(progress.read_rows.load(std::memory_order_relaxed), std::memory_order_relaxed);
        });

        ReadBufferFromString istr(sql);
        StreamingCallbackWriteBuffer ostr(emit_chunk, cancelled, rows_read);
        executeQuery(istr, ostr, context, {});
        ostr.finalize();
    }

    UInt64 insertBatch(const ZapAuthContext & auth, const ZapColumnarBatch & batch) override
    {
        if (batch.table.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "ZAP insert: table name is required");

        const String database = !batch.database.empty() ? batch.database : auth.database;
        const String format = !batch.format.empty() ? batch.format : "Native";

        Session session(server.context(), ClientInfo::Interface::TCP, /*is_secure=*/auth.tls_info.has_value());
        authenticateSession(session, auth);
        session.makeSessionContext();
        ContextMutablePtr context = session.makeQueryContext();

        if (!database.empty())
            context->setCurrentDatabase(database);

        String sql = "INSERT INTO ";
        if (!database.empty())
            sql += backQuoteIfNeed(database) + ".";
        sql += backQuoteIfNeed(batch.table);

        if (!batch.columns.empty())
        {
            sql += " (";
            for (size_t i = 0; i < batch.columns.size(); ++i)
            {
                if (i > 0)
                    sql += ", ";
                sql += backQuoteIfNeed(batch.columns[i].name);
            }
            sql += ")";
        }

        sql += " FORMAT " + format + "\n";
        if (!batch.payload.empty())
        {
            sql.append(batch.payload);
        }
        else if (!batch.columns.empty())
        {
            for (const auto & col : batch.columns)
                sql.append(col.data);
        }

        std::atomic<UInt64> written{0};
        context->setProgressCallback([&written](const Progress & progress)
        {
            written.fetch_add(progress.written_rows.load(std::memory_order_relaxed), std::memory_order_relaxed);
        });

        ReadBufferFromString istr(sql);
        WriteBufferFromOwnString ostr;
        executeQuery(istr, ostr, context, {});
        const UInt64 reported = written.load(std::memory_order_relaxed);
        return reported > 0 ? reported : batch.row_count;
    }

private:
    String authenticateSession(Session & session, const ZapAuthContext & auth)
    {
        const auto & peer_addr = auth.peer_address.port() != 0 ? auth.peer_address : local_address;

#if USE_SSL
        std::optional<X509Certificate> peer_x509;
        if (auth.tls_info && !auth.tls_info->peer_cert_pem.empty())
        {
            auto certs = X509Certificate::fromBuffer(auth.tls_info->peer_cert_pem);
            if (!certs.empty())
            {
                peer_x509.emplace(std::move(certs.front()));
                session.setClientCertificate(*peer_x509);
            }
        }
#endif

        /// 1. IAM / bearer token authentication.
        if (!auth.token.empty())
        {
            if (iam_token_verifier)
            {
                auto verified_user = iam_token_verifier(auth.token);
                if (!verified_user || verified_user->empty())
                    throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "ZAP IAM token verification failed");
                if (!auth.user.empty() && auth.user != *verified_user)
                    throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "ZAP IAM token subject mismatch");
                session.authenticate(AlwaysAllowCredentials(*verified_user), peer_addr, local_address);
                return *verified_user;
            }
            if (!auth.user.empty())
            {
                session.authenticate(BasicCredentials(auth.user, auth.token), peer_addr, local_address);
                return auth.user;
            }
            throw Exception(
                ErrorCodes::AUTHENTICATION_FAILED,
                "ZAP IAM bearer token rejected: no IAM verifier configured and no user identity supplied");
        }

        /// 2. Explicit username/password credentials via native AccessControl.
        if (!auth.user.empty())
        {
            session.authenticate(BasicCredentials(auth.user, auth.password), peer_addr, local_address);
            return auth.user;
        }

        /// 3. Verified Pure-PQ mTLS client certificate identity via SSLCertificateCredentials.
#if USE_SSL
        if (peer_x509.has_value())
        {
            const String cert_user = auth.tls_info->peer_subject_cn;
            if (cert_user.empty())
                throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "ZAP mTLS client certificate has empty CommonName");
            session.authenticate(
                SSLCertificateCredentials(cert_user, peer_x509->extractAllSubjects()),
                peer_addr,
                local_address);
            return cert_user;
        }
#endif

        /// 4. Fail-closed: never fall back to hardcoded ("default", "") when require_auth is enabled.
        if (require_auth)
            throw Exception(
                ErrorCodes::AUTHENTICATION_FAILED,
                "ZAP authentication required: provide credentials, IAM token, or verified Pure-PQ mTLS client certificate");

        session.authenticate(BasicCredentials("default", ""), peer_addr, local_address);
        return "default";
    }

    IServer & server;
    Poco::Net::SocketAddress local_address;
    bool require_auth;
    std::function<std::optional<String>(const String &)> iam_token_verifier;
};

ZapAuthContext buildAuthContext(
    const Zap::AuthCredentials::Reader & reader,
    const std::optional<ZapAuthContext> & session_auth,
    const Poco::Net::SocketAddress & peer_address,
    const std::optional<PurePQHandshakeInfo> & tls_info)
{
    ZapAuthContext out;
    out.peer_address = peer_address;
    out.tls_info = tls_info;

    const String req_user(reader.getUser().cStr(), reader.getUser().size());
    const String req_pass(reader.getPassword().cStr(), reader.getPassword().size());
    const String req_tok(reader.getToken().cStr(), reader.getToken().size());
    const String req_db(reader.getDatabase().cStr(), reader.getDatabase().size());

    if (!req_user.empty() || !req_pass.empty() || !req_tok.empty())
    {
        out.user = req_user;
        out.password = req_pass;
        out.token = req_tok;
        out.database = req_db;
        return out;
    }

    if (session_auth.has_value())
    {
        out = *session_auth;
        if (!req_db.empty())
            out.database = req_db;
        out.peer_address = peer_address;
        out.tls_info = tls_info;
        return out;
    }

    out.database = req_db;
    return out;
}

ZapColumnarBatch copyColumnarBatch(
    const Zap::ColumnarBatch::Reader & reader,
    const String & default_db,
    const String & default_table,
    const String & default_format)
{
    ZapColumnarBatch batch;
    batch.database = reader.getDatabase().size() > 0
        ? String(reader.getDatabase().cStr(), reader.getDatabase().size())
        : default_db;
    batch.table = reader.getTable().size() > 0
        ? String(reader.getTable().cStr(), reader.getTable().size())
        : default_table;
    batch.format = reader.getFormat().size() > 0
        ? String(reader.getFormat().cStr(), reader.getFormat().size())
        : default_format;
    batch.row_count = reader.getRowCount();

    const auto payload = reader.getPayload();
    if (payload.size() > 0)
        batch.payload.assign(reinterpret_cast<const char *>(payload.begin()), payload.size());

    const auto cols = reader.getColumns();
    batch.columns.reserve(cols.size());
    for (const auto col : cols)
    {
        ZapColumnChunk chunk;
        chunk.name.assign(col.getName().cStr(), col.getName().size());
        chunk.type.assign(col.getType().cStr(), col.getType().size());
        const auto data = col.getData();
        chunk.data.assign(reinterpret_cast<const char *>(data.begin()), data.size());
        batch.columns.push_back(std::move(chunk));
    }
    return batch;
}

/// Shared bounded producer-consumer channel backing QueryResultStream.
struct QueryStreamState
{
    static constexpr size_t MAX_BUFFERED_CHUNKS = 32;

    std::mutex mu;
    std::condition_variable cv_producer;
    std::condition_variable cv_consumer;
    std::deque<ZapQueryChunk> chunks;
    bool finished = false;
    String error;
    std::atomic<bool> cancelled{false};

    bool push(String && data, UInt64 rows_read)
    {
        std::unique_lock lock(mu);
        cv_producer.wait(lock, [this] { return cancelled.load(std::memory_order_acquire) || chunks.size() < MAX_BUFFERED_CHUNKS; });
        if (cancelled.load(std::memory_order_acquire))
            return false;
        chunks.push_back(ZapQueryChunk{.data = std::move(data), .done = false, .rows_read = rows_read});
        cv_consumer.notify_one();
        return true;
    }

    void finish(String err = {})
    {
        std::lock_guard lock(mu);
        if (!err.empty() && error.empty())
            error = std::move(err);
        finished = true;
        cv_consumer.notify_all();
    }

    void cancel()
    {
        cancelled.store(true, std::memory_order_release);
        std::lock_guard lock(mu);
        finished = true;
        chunks.clear();
        cv_producer.notify_all();
        cv_consumer.notify_all();
    }

    ZapQueryChunk pop(uint32_t max_bytes)
    {
        std::unique_lock lock(mu);
        cv_consumer.wait(lock, [this] { return !chunks.empty() || finished; });
        if (!chunks.empty())
        {
            auto & front = chunks.front();
            if (max_bytes > 0 && front.data.size() > max_bytes)
            {
                ZapQueryChunk slice;
                slice.data = front.data.substr(0, max_bytes);
                slice.rows_read = front.rows_read;
                slice.done = false;
                front.data.erase(0, max_bytes);
                return slice;
            }
            ZapQueryChunk item = std::move(front);
            chunks.pop_front();
            cv_producer.notify_one();
            return item;
        }
        if (!error.empty())
            throw std::runtime_error(error);
        return ZapQueryChunk{.data = {}, .done = true, .rows_read = 0};
    }
};

class QueryResultStreamImpl final : public Zap::QueryResultStream::Server
{
public:
    QueryResultStreamImpl(std::shared_ptr<QueryStreamState> state_, std::shared_ptr<ZapWorkerPool> pool_)
        : state(std::move(state_))
        , pool(std::move(pool_))
    {
    }

    ~QueryResultStreamImpl() { state->cancel(); }

    kj::Promise<void> nextChunk(NextChunkContext context) override
    {
        const uint32_t max_bytes = context.getParams().getMaxBytes();
        auto paf = kj::newPromiseAndCrossThreadFulfiller<ZapQueryChunk>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<ZapQueryChunk>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([st = state, max_bytes, fulfiller]() mutable
        {
            try
            {
                auto chunk = st->pop(max_bytes);
                (*fulfiller)->fulfill(std::move(chunk));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([context = kj::mv(context)](ZapQueryChunk && chunk) mutable
        {
            auto res = context.getResults();
            res.setChunk(::zap::Data::Reader(reinterpret_cast<const kj::byte *>(chunk.data.data()), chunk.data.size()));
            res.setDone(chunk.done);
            res.setRowsRead(chunk.rows_read);
        });
    }

    kj::Promise<void> cancel(CancelContext /*context*/) override
    {
        state->cancel();
        return kj::READY_NOW;
    }

private:
    std::shared_ptr<QueryStreamState> state;
    std::shared_ptr<ZapWorkerPool> pool;
};

class BatchInsertStreamImpl final : public Zap::BatchInsertStream::Server
{
public:
    BatchInsertStreamImpl(
        std::shared_ptr<IZapExecutor> executor_,
        std::shared_ptr<ZapWorkerPool> pool_,
        ZapAuthContext auth_,
        String database_,
        String table_,
        String format_)
        : executor(std::move(executor_))
        , pool(std::move(pool_))
        , auth(std::move(auth_))
        , database(std::move(database_))
        , table(std::move(table_))
        , format(std::move(format_))
    {
    }

    kj::Promise<void> pushBatch(PushBatchContext context) override
    {
        if (finished.load(std::memory_order_acquire))
            KJ_FAIL_REQUIRE("BatchInsertStream already finished");

        auto params = context.getParams();
        ZapColumnarBatch batch = copyColumnarBatch(params.getBatch(), database, table, format);
        ZapAuthContext call_auth = auth;

        auto paf = kj::newPromiseAndCrossThreadFulfiller<UInt64>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<UInt64>>>(kj::mv(paf.fulfiller));
        auto inflight_guard = inflight;
        inflight_guard->fetch_add(1, std::memory_order_acq_rel);

        const bool submitted = pool->trySubmit([exec = executor, call_auth = std::move(call_auth), batch = std::move(batch), total = total_written, inflight_guard, inflight_mu = inflight_mu, inflight_cv = inflight_cv, fulfiller]() mutable
        {
            try
            {
                UInt64 written = exec->insertBatch(call_auth, batch);
                total->fetch_add(written, std::memory_order_relaxed);
                if (inflight_guard->fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    std::lock_guard lk(*inflight_mu);
                    inflight_cv->notify_all();
                }
                (*fulfiller)->fulfill(std::move(written));
            }
            catch (const std::exception & e)
            {
                if (inflight_guard->fetch_sub(1, std::memory_order_acq_rel) == 1)
                {
                    std::lock_guard lk(*inflight_mu);
                    inflight_cv->notify_all();
                }
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
        {
            if (inflight_guard->fetch_sub(1, std::memory_order_acq_rel) == 1)
            {
                std::lock_guard lk(*inflight_mu);
                inflight_cv->notify_all();
            }
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");
        }

        return paf.promise.then([context = kj::mv(context)](UInt64 written) mutable
        {
            context.getResults().setWritten(written);
        });
    }

    kj::Promise<void> finish(FinishContext context) override
    {
        finished.store(true, std::memory_order_release);
        auto paf = kj::newPromiseAndCrossThreadFulfiller<UInt64>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<UInt64>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([total = total_written, inflight_cnt = inflight, inflight_mu = inflight_mu, inflight_cv = inflight_cv, fulfiller]() mutable
        {
            std::unique_lock lk(*inflight_mu);
            inflight_cv->wait(lk, [&] { return inflight_cnt->load(std::memory_order_acquire) == 0; });
            UInt64 sum = total->load(std::memory_order_acquire);
            (*fulfiller)->fulfill(std::move(sum));
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([context = kj::mv(context)](UInt64 sum) mutable
        {
            context.getResults().setTotalWritten(sum);
        });
    }

private:
    std::shared_ptr<IZapExecutor> executor;
    std::shared_ptr<ZapWorkerPool> pool;
    ZapAuthContext auth;
    String database;
    String table;
    String format;
    std::atomic<bool> finished{false};
    std::shared_ptr<std::atomic<UInt64>> total_written = std::make_shared<std::atomic<UInt64>>(0);
    std::shared_ptr<std::atomic<size_t>> inflight = std::make_shared<std::atomic<size_t>>(0);
    std::shared_ptr<std::mutex> inflight_mu = std::make_shared<std::mutex>();
    std::shared_ptr<std::condition_variable> inflight_cv = std::make_shared<std::condition_variable>();
};

/// Per-connection ZAP bootstrap capability. All query/insert/auth execution is offloaded
/// to ZapWorkerPool via CrossThreadPromiseFulfiller so the KJ event loop never blocks.
class DatastoreCapability final : public Zap::Datastore::Server
{
public:
    DatastoreCapability(
        std::shared_ptr<IZapExecutor> executor_,
        std::shared_ptr<ZapWorkerPool> pool_,
        Poco::Net::SocketAddress peer_address_,
        std::optional<PurePQHandshakeInfo> tls_info_)
        : executor(std::move(executor_))
        , pool(std::move(pool_))
        , peer_address(std::move(peer_address_))
        , tls_info(std::move(tls_info_))
    {
    }

    kj::Promise<void> authenticate(AuthenticateContext context) override
    {
        auto params = context.getParams();
        ZapAuthContext auth = buildAuthContext(params.getAuth(), std::nullopt, peer_address, tls_info);

        auto paf = kj::newPromiseAndCrossThreadFulfiller<String>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<String>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([exec = executor, auth, fulfiller]() mutable
        {
            try
            {
                String verified_user = exec->authenticate(auth);
                (*fulfiller)->fulfill(std::move(verified_user));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([this, context = kj::mv(context), auth = std::move(auth)](String && verified_user) mutable
        {
            auth.user = verified_user;
            session_auth = std::move(auth);
            auto res = context.getResults();
            res.setAuthenticated(true);
            res.setUser(kj::StringPtr(verified_user.data(), verified_user.size()));
        });
    }

    kj::Promise<void> execQuery(ExecQueryContext context) override
    {
        auto params = context.getParams();
        String sql(params.getSql().cStr(), params.getSql().size());
        String format(params.getFormat().cStr(), params.getFormat().size());
        ZapAuthContext auth = buildAuthContext(params.getAuth(), session_auth, peer_address, tls_info);

        auto paf = kj::newPromiseAndCrossThreadFulfiller<String>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<String>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([exec = executor, auth = std::move(auth), sql = std::move(sql), format = std::move(format), fulfiller]() mutable
        {
            try
            {
                String result = exec->execQuery(auth, sql, format);
                (*fulfiller)->fulfill(std::move(result));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([context = kj::mv(context)](String && result) mutable
        {
            context.getResults().setResult(
                ::zap::Data::Reader(reinterpret_cast<const kj::byte *>(result.data()), result.size()));
        });
    }

    kj::Promise<void> insert(InsertContext context) override
    {
        auto params = context.getParams();
        ZapColumnarBatch batch;
        batch.database.assign(params.getDatabase().cStr(), params.getDatabase().size());
        batch.table.assign(params.getTable().cStr(), params.getTable().size());
        batch.format.assign(params.getFormat().cStr(), params.getFormat().size());
        const auto rows = params.getRows();
        batch.payload.assign(reinterpret_cast<const char *>(rows.begin()), rows.size());

        ZapAuthContext auth = buildAuthContext(params.getAuth(), session_auth, peer_address, tls_info);

        auto paf = kj::newPromiseAndCrossThreadFulfiller<UInt64>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<UInt64>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([exec = executor, auth = std::move(auth), batch = std::move(batch), fulfiller]() mutable
        {
            try
            {
                UInt64 written = exec->insertBatch(auth, batch);
                (*fulfiller)->fulfill(std::move(written));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([context = kj::mv(context)](UInt64 written) mutable
        {
            context.getResults().setWritten(written);
        });
    }

    kj::Promise<void> insertColumnarBatch(InsertColumnarBatchContext context) override
    {
        auto params = context.getParams();
        auto batch_reader = params.getBatch();
        ZapColumnarBatch batch = copyColumnarBatch(batch_reader, "", "", "Native");
        ZapAuthContext auth = buildAuthContext(batch_reader.getAuth(), session_auth, peer_address, tls_info);

        auto paf = kj::newPromiseAndCrossThreadFulfiller<UInt64>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<UInt64>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([exec = executor, auth = std::move(auth), batch = std::move(batch), fulfiller]() mutable
        {
            try
            {
                UInt64 written = exec->insertBatch(auth, batch);
                (*fulfiller)->fulfill(std::move(written));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then([context = kj::mv(context)](UInt64 written) mutable
        {
            context.getResults().setWritten(written);
        });
    }

    kj::Promise<void> openInsertStream(OpenInsertStreamContext context) override
    {
        auto params = context.getParams();
        String database(params.getDatabase().cStr(), params.getDatabase().size());
        String table(params.getTable().cStr(), params.getTable().size());
        String format(params.getFormat().cStr(), params.getFormat().size());
        if (format.empty())
            format = "Native";

        ZapAuthContext auth = buildAuthContext(params.getAuth(), session_auth, peer_address, tls_info);
        if (auth.database.empty())
            auth.database = database;

        auto paf = kj::newPromiseAndCrossThreadFulfiller<String>();
        auto fulfiller = std::make_shared<kj::Own<kj::CrossThreadPromiseFulfiller<String>>>(kj::mv(paf.fulfiller));

        const bool submitted = pool->trySubmit([exec = executor, auth, fulfiller]() mutable
        {
            try
            {
                String verified = exec->authenticate(auth);
                (*fulfiller)->fulfill(std::move(verified));
            }
            catch (const std::exception & e)
            {
                (*fulfiller)->reject(KJ_EXCEPTION(FAILED, e.what()));
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        return paf.promise.then(
            [this, context = kj::mv(context), auth = std::move(auth), database = std::move(database), table = std::move(table), format = std::move(format)](
                String && verified_user) mutable
            {
                auth.user = std::move(verified_user);
                context.getResults().setStream(kj::heap<BatchInsertStreamImpl>(
                    executor, pool, std::move(auth), std::move(database), std::move(table), std::move(format)));
            });
    }

    kj::Promise<void> streamQuery(StreamQueryContext context) override
    {
        auto params = context.getParams();
        String sql(params.getSql().cStr(), params.getSql().size());
        String format(params.getFormat().cStr(), params.getFormat().size());
        ZapAuthContext auth = buildAuthContext(params.getAuth(), session_auth, peer_address, tls_info);

        auto state = std::make_shared<QueryStreamState>();
        const bool submitted = pool->trySubmit([exec = executor, auth = std::move(auth), sql = std::move(sql), format = std::move(format), state]() mutable
        {
            try
            {
                exec->streamQuery(
                    auth,
                    sql,
                    format,
                    [&state](String && chunk, UInt64 rows_read) -> bool
                    {
                        return state->push(std::move(chunk), rows_read);
                    },
                    state->cancelled);
                state->finish();
            }
            catch (const std::exception & e)
            {
                state->finish(e.what());
            }
        });
        if (!submitted)
            KJ_FAIL_REQUIRE("ZAP worker pool queue full");

        context.getResults().setStream(kj::heap<QueryResultStreamImpl>(std::move(state), pool));
        return kj::READY_NOW;
    }

private:
    std::shared_ptr<IZapExecutor> executor;
    std::shared_ptr<ZapWorkerPool> pool;
    Poco::Net::SocketAddress peer_address;
    std::optional<PurePQHandshakeInfo> tls_info;
    std::optional<ZapAuthContext> session_auth;
};

Poco::Net::SocketAddress extractPeerAddress(kj::AsyncIoStream & stream, const Poco::Net::SocketAddress & fallback)
{
    try
    {
        sockaddr_storage ss{};
        uint len = sizeof(ss);
        stream.getpeername(reinterpret_cast<sockaddr *>(&ss), &len);
        if (ss.ss_family == AF_INET)
        {
            auto * sin = reinterpret_cast<const sockaddr_in *>(&ss);
            char ip[INET_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip)))
                return Poco::Net::SocketAddress(ip, ntohs(sin->sin_port));
        }
        else if (ss.ss_family == AF_INET6)
        {
            auto * sin6 = reinterpret_cast<const sockaddr_in6 *>(&ss);
            char ip[INET6_ADDRSTRLEN]{};
            if (::inet_ntop(AF_INET6, &sin6->sin6_addr, ip, sizeof(ip)))
                return Poco::Net::SocketAddress(ip, ntohs(sin6->sin6_port));
        }
    }
    catch (...)
    {
    }
    return fallback;
}

/// Manages per-connection Pure-PQ mTLS handshakes and zap::RpcSystem lifetimes on the KJ loop.
class ZapConnectionAcceptor final : private kj::TaskSet::ErrorHandler
{
public:
    ZapConnectionAcceptor(
        std::shared_ptr<IZapExecutor> executor_,
        std::shared_ptr<ZapWorkerPool> pool_,
        const ZapServerConfig & config_,
        Poco::Net::SocketAddress local_address_,
        std::atomic<size_t> & current_connections_,
        Poco::Logger * log_,
#if USE_SSL
        SSL_CTX * ssl_ctx_)
#else
        void * ssl_ctx_)
#endif
        : executor(std::move(executor_))
        , pool(std::move(pool_))
        , config(config_)
        , local_address(std::move(local_address_))
        , current_connections(current_connections_)
        , log(log_)
        , ssl_ctx(ssl_ctx_)
        , tasks(*this)
    {
    }

    kj::Promise<void> acceptLoop(kj::ConnectionReceiver & listener)
    {
        return listener.accept().then([this, &listener](kj::Own<kj::AsyncIoStream> && raw_conn)
        {
            handleConnection(kj::mv(raw_conn));
            return acceptLoop(listener);
        });
    }

private:
    struct ActiveRpcConnection
    {
        kj::Own<kj::AsyncIoStream> stream;
        zap::TwoPartyVatNetwork network;
        zap::RpcSystem<zap::rpc::twoparty::VatId> rpc_system;
        std::atomic<size_t> & counter;

        ActiveRpcConnection(
            kj::Own<kj::AsyncIoStream> && stream_,
            zap::Capability::Client bootstrap,
            std::atomic<size_t> & counter_)
            : stream(kj::mv(stream_))
            , network(*stream, zap::rpc::twoparty::Side::SERVER)
            , rpc_system(zap::makeRpcServer(network, kj::mv(bootstrap)))
            , counter(counter_)
        {
            counter.fetch_add(1, std::memory_order_relaxed);
        }

        ~ActiveRpcConnection()
        {
            counter.fetch_sub(1, std::memory_order_relaxed);
        }
    };

    void handleConnection(kj::Own<kj::AsyncIoStream> && raw_conn)
    {
        Poco::Net::SocketAddress peer_addr = extractPeerAddress(*raw_conn, local_address);

#if USE_SSL
        if (config.tls.enabled)
        {
            auto tls_stream = kj::heap<PurePQTlsAsyncIoStream>(kj::mv(raw_conn), ssl_ctx, config.tls, /*is_server=*/true);
            auto * tls_raw = tls_stream.get();
            auto hs_promise = tls_raw->handshake().then(
                [this, tls_stream = kj::mv(tls_stream), peer_addr = std::move(peer_addr)](PurePQHandshakeInfo info) mutable -> kj::Promise<void>
                {
                    auto cap = kj::heap<DatastoreCapability>(executor, pool, peer_addr, std::move(info));
                    auto active = kj::heap<ActiveRpcConnection>(kj::mv(tls_stream), kj::mv(cap), current_connections);
                    auto disconnect = active->network.onDisconnect();
                    return disconnect.attach(kj::mv(active));
                });
            tasks.add(kj::mv(hs_promise));
            return;
        }
#endif

        auto cap = kj::heap<DatastoreCapability>(executor, pool, peer_addr, std::nullopt);
        auto active = kj::heap<ActiveRpcConnection>(kj::mv(raw_conn), kj::mv(cap), current_connections);
        auto disconnect = active->network.onDisconnect();
        tasks.add(disconnect.attach(kj::mv(active)));
    }

    void taskFailed(kj::Exception && exception) override
    {
        if (log)
            LOG_WARNING(log, "ZAP connection rejected/closed: {}", std::string(exception.getDescription().cStr()));
    }

    std::shared_ptr<IZapExecutor> executor;
    std::shared_ptr<ZapWorkerPool> pool;
    const ZapServerConfig & config;
    Poco::Net::SocketAddress local_address;
    std::atomic<size_t> & current_connections;
    Poco::Logger * log;
#if USE_SSL
    SSL_CTX * ssl_ctx;
#else
    [[maybe_unused]] void * ssl_ctx;
#endif
    kj::TaskSet tasks;
};

} /// namespace

struct ZapServer::Runtime
{
    std::mutex mutex;
    std::condition_variable ready_cv;
    bool ready = false;
    String startup_error;
    kj::Own<kj::CrossThreadPromiseFulfiller<void>> stop_fulfiller;
    std::shared_ptr<ZapWorkerPool> worker_pool;
};

ZapServer::ZapServer(IServer & server_, const Poco::Net::SocketAddress & address_)
    : ZapServer(server_, address_, ZapServerConfig::fromConfiguration(server_.config()))
{
}

ZapServer::ZapServer(IServer & server_, const Poco::Net::SocketAddress & address_, ZapServerConfig config_)
    : ZapServer(
          std::make_shared<DefaultZapExecutor>(server_, address_, config_.require_auth, config_.iam_token_verifier),
          address_,
          std::move(config_))
{
}

ZapServer::ZapServer(
    std::shared_ptr<IZapExecutor> executor_,
    const Poco::Net::SocketAddress & address_,
    ZapServerConfig config_)
    : executor(std::move(executor_))
    , address(address_)
    , config(std::move(config_))
    , log(&Poco::Logger::get("ZapServer"))
    , bound_port(address_.port())
    , runtime(std::make_unique<Runtime>())
{
    /// Validate Pure-PQ TLS policy fail-closed at construction time.
    if (config.tls.enabled)
        validatePurePQTLSConfig(config.tls, /*is_server=*/true);
}

ZapServer::~ZapServer()
{
    try
    {
        stop();
    }
    catch (...)
    {
    }
}

size_t ZapServer::currentThreads() const
{
    size_t n = runtime_thread.joinable() ? 1 : 0;
    if (runtime && runtime->worker_pool)
        n += runtime->worker_pool->threadCount();
    return n;
}

size_t ZapServer::activeWorkerCount() const
{
    return (runtime && runtime->worker_pool) ? runtime->worker_pool->activeCount() : 0;
}

void ZapServer::start()
{
    if (runtime_thread.joinable())
        return;
    should_stop.store(false, std::memory_order_release);
    {
        std::lock_guard lock(runtime->mutex);
        runtime->ready = false;
        runtime->startup_error.clear();
        runtime->stop_fulfiller = nullptr;
    }
    runtime->worker_pool = std::make_shared<ZapWorkerPool>(config.worker_threads, config.max_queue_size);
    runtime_thread = std::thread([this] { run(); });

    std::unique_lock lock(runtime->mutex);
    runtime->ready_cv.wait(lock, [this] { return runtime->ready; });
    if (!runtime->startup_error.empty())
    {
        const String err = runtime->startup_error;
        lock.unlock();
        stop();
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "ZapServer failed to start on {}: {}", address.toString(), err);
    }
}

void ZapServer::stop()
{
    should_stop.store(true, std::memory_order_release);
    if (runtime_thread.joinable())
    {
        {
            std::unique_lock lock(runtime->mutex);
            runtime->ready_cv.wait(lock, [this] { return runtime->ready; });
            if (runtime->stop_fulfiller)
                runtime->stop_fulfiller->fulfill();
        }
        runtime_thread.join();
    }
    if (runtime && runtime->worker_pool)
    {
        runtime->worker_pool->shutdown();
        runtime->worker_pool.reset();
    }
}

void ZapServer::run()
{
    DB::setThreadName("ZapEventLoop");
    try
    {
#if USE_SSL
        SSLContextPtr ssl_ctx;
        if (config.tls.enabled)
            ssl_ctx = createPurePQTLSServerContext(config.tls);
#else
        if (config.tls.enabled)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "ZapServer: Pure-PQ TLS enabled but USE_SSL=0");
        void * ssl_ctx_dummy = nullptr;
        (void)ssl_ctx_dummy;
#endif

        auto io = kj::setupAsyncIo();
        auto paf = kj::newPromiseAndCrossThreadFulfiller<void>();

        const std::string host = address.host().toString();
        auto parsed = io.provider->getNetwork()
                          .parseAddress(kj::StringPtr(host.c_str()), address.port())
                          .wait(io.waitScope);
        auto listener = parsed->listen();
        bound_port.store(static_cast<UInt16>(listener->getPort()), std::memory_order_release);

        {
            std::lock_guard lock(runtime->mutex);
            runtime->stop_fulfiller = kj::mv(paf.fulfiller);
            runtime->ready = true;
        }
        runtime->ready_cv.notify_all();

        LOG_INFO(
            log,
            "ZAP server listening on {}:{} (tls={}, pure_pq={}, mtls={}, workers={}, require_auth={})",
            host,
            bound_port.load(std::memory_order_relaxed),
            config.tls.enabled,
            config.tls.pure_pq,
            config.tls.require_client_cert,
            runtime->worker_pool->threadCount(),
            config.require_auth);

        ZapConnectionAcceptor acceptor(
            executor,
            runtime->worker_pool,
            config,
            address,
            current_connections,
            log,
#if USE_SSL
            ssl_ctx.get()
#else
            nullptr
#endif
        );

        acceptor.acceptLoop(*listener).exclusiveJoin(kj::mv(paf.promise)).wait(io.waitScope);

        LOG_INFO(log, "ZAP server stopped on {}:{}", host, bound_port.load(std::memory_order_relaxed));
    }
    catch (const kj::Exception & e)
    {
        {
            std::lock_guard lock(runtime->mutex);
            if (!runtime->ready)
                runtime->startup_error = std::string(e.getDescription().cStr());
            runtime->ready = true;
        }
        runtime->ready_cv.notify_all();
        LOG_ERROR(log, "ZAP server error on {}: {}", address.toString(), std::string(e.getDescription().cStr()));
    }
    catch (const std::exception & e)
    {
        {
            std::lock_guard lock(runtime->mutex);
            if (!runtime->ready)
                runtime->startup_error = e.what();
            runtime->ready = true;
        }
        runtime->ready_cv.notify_all();
        LOG_ERROR(log, "ZAP server error on {}: {}", address.toString(), e.what());
    }
}

}

#endif
