#include <gtest/gtest.h>

#include "config.h"

#if USE_ZAP

#include <Common/Crypto/PurePQTLS.h>
#include <Common/Exception.h>
#include <Server/ZapPQTlsStream.h>
#include <Server/ZapServer.h>
#include <Server/datastore.zap.h>

#include <kj/async-io.h>
#include <zap/rpc-twoparty.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#if USE_SSL
#    include <openssl/ssl.h>
#endif

#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using namespace DB;

namespace
{

/// Deterministic in-memory IZapExecutor enforcing real auth (Basic, IAM token, or verified mTLS CN),
/// supporting slow queries (to prove zero HOL blocking), streaming chunks, and columnar batch counts.
class TestZapExecutor final : public IZapExecutor
{
public:
    TestZapExecutor()
    {
        users["alice"] = "secret-pq-pass";
        users["ingestor"] = "ingest-pass";
        iam_tokens["hanzo-iam-valid-token"] = "iam-svc";
        mtls_allowed_cns["o11y-mtls-client"] = "o11y-mtls-client";
    }

    String authenticate(const ZapAuthContext & auth) override
    {
        if (!auth.token.empty())
        {
            auto it = iam_tokens.find(auth.token);
            if (it == iam_tokens.end())
                throw std::runtime_error("AUTHENTICATION_FAILED: invalid IAM token");
            return it->second;
        }
        if (!auth.user.empty())
        {
            auto it = users.find(auth.user);
            if (it == users.end() || it->second != auth.password)
                throw std::runtime_error("AUTHENTICATION_FAILED: invalid username or password");
            return auth.user;
        }
        if (auth.tls_info.has_value() && !auth.tls_info->peer_subject_cn.empty())
        {
            auto it = mtls_allowed_cns.find(auth.tls_info->peer_subject_cn);
            if (it != mtls_allowed_cns.end())
                return it->second;
        }
        throw std::runtime_error("AUTHENTICATION_FAILED: credentials, IAM token, or authorized mTLS cert required");
    }

    String execQuery(const ZapAuthContext & auth, const String & sql, const String & format) override
    {
        const String user = authenticate(auth);
        if (sql == "SLEEP_400MS")
        {
            slow_started.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
            return "slept:" + user;
        }
        return "ok:" + user + ":" + format + ":" + sql;
    }

    void streamQuery(
        const ZapAuthContext & auth,
        const String & sql,
        const String & /*format*/,
        const std::function<bool(String && chunk, UInt64 rows_read)> & emit_chunk,
        const std::atomic<bool> & cancelled) override
    {
        const String user = authenticate(auth);
        if (sql == "STREAM_INFINITE")
        {
            for (UInt64 i = 0; i < 100000 && !cancelled.load(std::memory_order_acquire); ++i)
            {
                if (!emit_chunk("row-" + std::to_string(i) + "\n", i + 1))
                    return;
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            return;
        }
        for (UInt64 i = 0; i < 4; ++i)
        {
            if (cancelled.load(std::memory_order_acquire))
                return;
            if (!emit_chunk("chunk-" + std::to_string(i) + "-" + user + "|", (i + 1) * 10))
                return;
        }
    }

    UInt64 insertBatch(const ZapAuthContext & auth, const ZapColumnarBatch & batch) override
    {
        authenticate(auth);
        if (batch.table.empty())
            throw std::runtime_error("BAD_ARGUMENTS: table required");
        UInt64 rows = batch.row_count > 0 ? batch.row_count : (batch.payload.empty() ? batch.columns.size() : 1);
        total_inserted_rows.fetch_add(rows, std::memory_order_relaxed);
        {
            std::lock_guard lk(mu);
            last_batch_columns = batch.columns.size();
        }
        return rows;
    }

    std::unordered_map<String, String> users;
    std::unordered_map<String, String> iam_tokens;
    std::unordered_map<String, String> mtls_allowed_cns;
    std::atomic<bool> slow_started{false};
    std::atomic<UInt64> total_inserted_rows{0};
    std::mutex mu;
    size_t last_batch_columns = 0;
};

#if USE_SSL

struct PQZapClientConn
{
    kj::AsyncIoContext io;
    SSLContextPtr ctx;
    kj::Own<PurePQTlsAsyncIoStream> stream;
    std::unique_ptr<zap::TwoPartyClient> rpc;
    Zap::Datastore::Client cap{nullptr};
    PurePQHandshakeInfo hs_info;

    PQZapClientConn(uint16_t port, const PurePQTLSConfig & client_tls)
        : io(kj::setupAsyncIo())
        , ctx(createPurePQTLSClientContext(client_tls))
    {
        auto addr = io.provider->getNetwork().parseAddress("127.0.0.1", port).wait(io.waitScope);
        auto raw = addr->connect().wait(io.waitScope);
        stream = kj::heap<PurePQTlsAsyncIoStream>(kj::mv(raw), ctx.get(), client_tls, /*is_server=*/false);
        hs_info = stream->handshake().wait(io.waitScope);
        rpc = std::make_unique<zap::TwoPartyClient>(*stream);
        cap = rpc->bootstrap().castAs<Zap::Datastore>();
    }
};

#endif

} /// namespace

#if USE_SSL

TEST(ZapServer, PurePQMtlsEnforcementRejectsPlaintextP256AndMissingClientCert)
{
    auto pki = generateEphemeralPurePQPKI("localhost", "o11y-mtls-client");
    auto p256 = generateEphemeralClassicalP256PKI("localhost", "p256-client");

    /// 1. Server config must reject classical P-256 groups fail-closed at construction!
    {
        ZapServerConfig bad_cfg;
        bad_cfg.tls.enabled = true;
        bad_cfg.tls.pure_pq = true;
        bad_cfg.tls.groups_override = "P-256";
        bad_cfg.tls.cert_pem = pki.server_cert_pem;
        bad_cfg.tls.key_pem = pki.server_key_pem;
        bad_cfg.tls.ca_pem = pki.ca_cert_pem;
        auto exec = std::make_shared<TestZapExecutor>();
        EXPECT_THROW((ZapServer(exec, Poco::Net::SocketAddress("127.0.0.1", 0), bad_cfg)), DB::Exception);
    }

    ZapServerConfig cfg;
    cfg.tls.enabled = true;
    cfg.tls.pure_pq = true;
    cfg.tls.require_client_cert = true;
    cfg.tls.cert_pem = pki.server_cert_pem;
    cfg.tls.key_pem = pki.server_key_pem;
    cfg.tls.ca_pem = pki.ca_cert_pem;
    cfg.worker_threads = 4;
    cfg.require_auth = true;

    auto exec = std::make_shared<TestZapExecutor>();
    ZapServer server(exec, Poco::Net::SocketAddress("127.0.0.1", 0), cfg);
    server.start();
    const uint16_t port = server.portNumber();
    ASSERT_GT(port, 0u);

    /// 2. Pure-PQ mTLS client (MLKEM1024 + ML-DSA-65) SUCCEEDS!
    {
        PurePQTLSConfig cli_tls;
        cli_tls.enabled = true;
        cli_tls.pure_pq = true;
        cli_tls.require_client_cert = true;
        cli_tls.cert_pem = pki.client_cert_pem;
        cli_tls.key_pem = pki.client_key_pem;
        cli_tls.ca_pem = pki.ca_cert_pem;
        cli_tls.server_name = "localhost";

        PQZapClientConn conn(port, cli_tls);
        EXPECT_EQ(conn.hs_info.protocol, "TLSv1.3");
        EXPECT_TRUE(isAllowedPQGroupName(conn.hs_info.group_name, /*pure_pq_only=*/true));
        EXPECT_EQ(conn.hs_info.peer_pubkey_alg, "ML-DSA-65");

        auto req = conn.cap.execQueryRequest();
        req.setSql("SELECT 1");
        req.setFormat("Native");
        auto resp = req.send().wait(conn.io.waitScope);
        auto bytes = resp.getResult();
        String result(reinterpret_cast<const char *>(bytes.begin()), bytes.size());
        EXPECT_EQ(result, "ok:o11y-mtls-client:Native:SELECT 1");
    }

    /// 3. Plaintext TCP ZAP client MUST be rejected fail-closed!
    {
        auto io = kj::setupAsyncIo();
        auto addr = io.provider->getNetwork().parseAddress("127.0.0.1", port).wait(io.waitScope);
        auto raw = addr->connect().wait(io.waitScope);
        zap::TwoPartyClient plain_client(*raw);
        auto cap = plain_client.bootstrap().castAs<Zap::Datastore>();
        auto req = cap.execQueryRequest();
        req.setSql("SELECT 1");
        req.setFormat("Native");
        EXPECT_THROW(req.send().wait(io.waitScope), kj::Exception);
    }

    /// 4. Classical P-256 TLS client MUST be rejected fail-closed!
    {
        int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in sin{};
        sin.sin_family = AF_INET;
        sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        sin.sin_port = htons(port);
        ASSERT_EQ(::connect(fd, reinterpret_cast<sockaddr *>(&sin), sizeof(sin)), 0);

        SSL_CTX * p256_ctx = SSL_CTX_new(TLS_client_method());
        ASSERT_NE(p256_ctx, nullptr);
        SSL_CTX_set_min_proto_version(p256_ctx, TLS1_3_VERSION);
        SSL_CTX_set1_groups_list(p256_ctx, "P-256");
        BIO * cbio = BIO_new_mem_buf(p256.client_cert_pem.data(), static_cast<int>(p256.client_cert_pem.size()));
        X509 * c = PEM_read_bio_X509(cbio, nullptr, nullptr, nullptr);
        BIO_free(cbio);
        BIO * kbio = BIO_new_mem_buf(p256.client_key_pem.data(), static_cast<int>(p256.client_key_pem.size()));
        EVP_PKEY * k = PEM_read_bio_PrivateKey(kbio, nullptr, nullptr, nullptr);
        BIO_free(kbio);
        SSL_CTX_use_certificate(p256_ctx, c);
        SSL_CTX_use_PrivateKey(p256_ctx, k);
        X509_free(c);
        EVP_PKEY_free(k);

        SSL * s = SSL_new(p256_ctx);
        SSL_set_fd(s, fd);
        EXPECT_NE(SSL_connect(s), 1);
        SSL_free(s);
        SSL_CTX_free(p256_ctx);
        ::close(fd);
    }

    /// 5. Pure-PQ client WITHOUT client certificate MUST be rejected fail-closed (mTLS)!
    {
        PurePQTLSConfig no_cert_tls;
        no_cert_tls.enabled = true;
        no_cert_tls.pure_pq = true;
        no_cert_tls.require_client_cert = false;
        no_cert_tls.ca_pem = pki.ca_cert_pem;
        no_cert_tls.server_name = "localhost";

        EXPECT_THROW(
            ([&]()
            {
                PQZapClientConn conn(port, no_cert_tls);
                auto req = conn.cap.execQueryRequest();
                req.setSql("SELECT 1");
                req.send().wait(conn.io.waitScope);
            })(),
            kj::Exception);
    }

    server.stop();
}

TEST(ZapServer, AuthRejectionIAMAndZeroHeadOfLineBlockingAndStreaming)
{
    auto pki = generateEphemeralPurePQPKI("localhost", "unmapped-mtls-cn");

    ZapServerConfig cfg;
    cfg.tls.enabled = true;
    cfg.tls.pure_pq = true;
    cfg.tls.require_client_cert = true;
    cfg.tls.cert_pem = pki.server_cert_pem;
    cfg.tls.key_pem = pki.server_key_pem;
    cfg.tls.ca_pem = pki.ca_cert_pem;
    cfg.worker_threads = 6;
    cfg.require_auth = true;

    auto exec = std::make_shared<TestZapExecutor>();
    ZapServer server(exec, Poco::Net::SocketAddress("127.0.0.1", 0), cfg);
    server.start();
    const uint16_t port = server.portNumber();

    PurePQTLSConfig cli_tls;
    cli_tls.enabled = true;
    cli_tls.pure_pq = true;
    cli_tls.require_client_cert = true;
    cli_tls.cert_pem = pki.client_cert_pem;
    cli_tls.key_pem = pki.client_key_pem;
    cli_tls.ca_pem = pki.ca_cert_pem;
    cli_tls.server_name = "localhost";

    /// 1. Auth rejection tests (unmapped CN -> MUST fail without valid user/pass or IAM token!).
    {
        PQZapClientConn conn(port, cli_tls);

        /// Unauthenticated call rejected fail-closed (no hardcoded "default").
        {
            auto req = conn.cap.execQueryRequest();
            req.setSql("SELECT 1");
            EXPECT_THROW(req.send().wait(conn.io.waitScope), kj::Exception);
        }

        /// Wrong password rejected fail-closed.
        {
            auto req = conn.cap.execQueryRequest();
            req.setSql("SELECT 1");
            auto auth = req.initAuth();
            auth.setUser("alice");
            auth.setPassword("wrong-pass");
            EXPECT_THROW(req.send().wait(conn.io.waitScope), kj::Exception);
        }

        /// Invalid IAM token rejected fail-closed.
        {
            auto req = conn.cap.execQueryRequest();
            req.setSql("SELECT 1");
            auto auth = req.initAuth();
            auth.setToken("bogus-iam-token");
            EXPECT_THROW(req.send().wait(conn.io.waitScope), kj::Exception);
        }

        /// Valid IAM token ACCEPTED.
        {
            auto req = conn.cap.execQueryRequest();
            req.setSql("SELECT iam");
            req.setFormat("JSONEachRow");
            auto auth = req.initAuth();
            auth.setToken("hanzo-iam-valid-token");
            auto resp = req.send().wait(conn.io.waitScope);
            auto bytes = resp.getResult();
            EXPECT_EQ(String(reinterpret_cast<const char *>(bytes.begin()), bytes.size()), "ok:iam-svc:JSONEachRow:SELECT iam");
        }

        /// Connection-scoped authenticate() RPC binds verified user for subsequent pipelined calls.
        {
            auto areq = conn.cap.authenticateRequest();
            auto a = areq.initAuth();
            a.setUser("alice");
            a.setPassword("secret-pq-pass");
            auto aresp = areq.send().wait(conn.io.waitScope);
            EXPECT_TRUE(aresp.getAuthenticated());
            EXPECT_EQ(String(aresp.getUser().cStr()), "alice");

            auto qreq = conn.cap.execQueryRequest();
            qreq.setSql("SELECT bound");
            qreq.setFormat("Native");
            auto qresp = qreq.send().wait(conn.io.waitScope);
            auto bytes = qresp.getResult();
            EXPECT_EQ(String(reinterpret_cast<const char *>(bytes.begin()), bytes.size()), "ok:alice:Native:SELECT bound");
        }
    }

    /// 2. Zero head-of-line blocking: slow 400ms query on Client A does NOT block fast queries on Client B!
    {
        std::thread slow_client([&]()
        {
            PQZapClientConn c(port, cli_tls);
            auto req = c.cap.execQueryRequest();
            req.setSql("SLEEP_400MS");
            auto a = req.initAuth();
            a.setUser("alice");
            a.setPassword("secret-pq-pass");
            auto resp = req.send().wait(c.io.waitScope);
            auto b = resp.getResult();
            EXPECT_EQ(String(reinterpret_cast<const char *>(b.begin()), b.size()), "slept:alice");
        });

        /// Wait until slow query has actually entered the worker thread.
        auto wait_start = std::chrono::steady_clock::now();
        while (!exec->slow_started.load(std::memory_order_acquire)
               && std::chrono::steady_clock::now() - wait_start < std::chrono::seconds(2))
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_TRUE(exec->slow_started.load(std::memory_order_acquire));

        /// Run 8 fast queries on Client B while slow query is still running; must finish well under 300ms!
        auto t0 = std::chrono::steady_clock::now();
        PQZapClientConn fast_conn(port, cli_tls);
        for (int i = 0; i < 8; ++i)
        {
            auto req = fast_conn.cap.execQueryRequest();
            String q = "FAST_" + std::to_string(i);
            req.setSql(q.c_str());
            req.setFormat("Native");
            auto a = req.initAuth();
            a.setUser("alice");
            a.setPassword("secret-pq-pass");
            auto resp = req.send().wait(fast_conn.io.waitScope);
            auto b = resp.getResult();
            EXPECT_EQ(String(reinterpret_cast<const char *>(b.begin()), b.size()), "ok:alice:Native:FAST_" + std::to_string(i));
        }
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
        EXPECT_LT(elapsed_ms, 300) << "Fast queries were head-of-line blocked by slow query (elapsed " << elapsed_ms << "ms)";

        slow_client.join();
    }

    /// 3. Streaming columnar batch insert & streaming query RPCs + concurrent multi-client safety!
    {
        PQZapClientConn conn(port, cli_tls);

        /// 3a. Single insertColumnarBatch with typed columns (o11y / hanzo-ds/go schema).
        {
            auto req = conn.cap.insertColumnarBatchRequest();
            auto batch = req.initBatch();
            batch.setDatabase("o11y");
            batch.setTable("otel_traces");
            batch.setFormat("Native");
            batch.setRowCount(100);
            auto cols = batch.initColumns(3);
            cols[0].setName("timestamp");
            cols[0].setType("DateTime64(9)");
            cols[0].setData(::zap::Data::Reader(reinterpret_cast<const kj::byte *>("ts"), 2));
            cols[1].setName("service");
            cols[1].setType("String");
            cols[1].setData(::zap::Data::Reader(reinterpret_cast<const kj::byte *>("api"), 3));
            cols[2].setName("duration_ns");
            cols[2].setType("UInt64");
            cols[2].setData(::zap::Data::Reader(reinterpret_cast<const kj::byte *>("42"), 2));
            auto a = batch.initAuth();
            a.setUser("ingestor");
            a.setPassword("ingest-pass");

            auto resp = req.send().wait(conn.io.waitScope);
            EXPECT_EQ(resp.getWritten(), 100u);
        }

        /// 3b. Pipelined openInsertStream -> 5 pushBatch -> finish.
        {
            auto oreq = conn.cap.openInsertStreamRequest();
            oreq.setDatabase("o11y");
            oreq.setTable("otel_logs");
            oreq.setFormat("RowBinary");
            auto a = oreq.initAuth();
            a.setUser("ingestor");
            a.setPassword("ingest-pass");
            auto stream = oreq.send().getStream();

            kj::Vector<kj::Promise<void>> inflight;
            for (int i = 0; i < 5; ++i)
            {
                auto preq = stream.pushBatchRequest();
                auto b = preq.initBatch();
                b.setRowCount(50);
                b.setPayload(::zap::Data::Reader(reinterpret_cast<const kj::byte *>("rowdata"), 7));
                inflight.add(preq.send().then([](auto resp) { EXPECT_EQ(resp.getWritten(), 50u); }));
            }
            kj::joinPromises(inflight.releaseAsArray()).wait(conn.io.waitScope);

            auto fin = stream.finishRequest().send().wait(conn.io.waitScope);
            EXPECT_EQ(fin.getTotalWritten(), 250u);
        }

        /// 3c. streamQuery multi-chunk + cancel.
        {
            auto sreq = conn.cap.streamQueryRequest();
            sreq.setSql("SELECT * FROM o11y.otel_logs");
            sreq.setFormat("JSONEachRow");
            auto a = sreq.initAuth();
            a.setToken("hanzo-iam-valid-token");
            auto qstream = sreq.send().getStream();

            String collected;
            UInt64 last_rows = 0;
            while (true)
            {
                auto nreq = qstream.nextChunkRequest();
                nreq.setMaxBytes(64);
                auto nresp = nreq.send().wait(conn.io.waitScope);
                auto c = nresp.getChunk();
                collected.append(reinterpret_cast<const char *>(c.begin()), c.size());
                if (nresp.getRowsRead() > last_rows)
                    last_rows = nresp.getRowsRead();
                if (nresp.getDone())
                    break;
            }
            EXPECT_EQ(collected, "chunk-0-iam-svc|chunk-1-iam-svc|chunk-2-iam-svc|chunk-3-iam-svc|");
            EXPECT_EQ(last_rows, 40u);

            /// Cancel infinite stream cleanly.
            auto inf_req = conn.cap.streamQueryRequest();
            inf_req.setSql("STREAM_INFINITE");
            auto ia = inf_req.initAuth();
            ia.setToken("hanzo-iam-valid-token");
            auto inf_stream = inf_req.send().getStream();
            auto first = inf_stream.nextChunkRequest().send().wait(conn.io.waitScope);
            EXPECT_FALSE(first.getDone());
            inf_stream.cancelRequest().send().wait(conn.io.waitScope);
        }
    }

    /// 4. Concurrent multi-client safety: 6 Pure-PQ mTLS clients x 20 RPCs simultaneously!
    {
        constexpr int CLIENTS = 6;
        constexpr int PER_CLIENT = 20;
        std::atomic<int> passed{0};
        std::vector<std::thread> threads;
        for (int c = 0; c < CLIENTS; ++c)
        {
            threads.emplace_back([&, c]()
            {
                PQZapClientConn conn(port, cli_tls);
                auto areq = conn.cap.authenticateRequest();
                auto a = areq.initAuth();
                a.setUser("alice");
                a.setPassword("secret-pq-pass");
                areq.send().wait(conn.io.waitScope);

                for (int i = 0; i < PER_CLIENT; ++i)
                {
                    auto req = conn.cap.execQueryRequest();
                    String q = "C" + std::to_string(c) + "_Q" + std::to_string(i);
                    req.setSql(q.c_str());
                    req.setFormat("Native");
                    auto resp = req.send().wait(conn.io.waitScope);
                    auto b = resp.getResult();
                    if (String(reinterpret_cast<const char *>(b.begin()), b.size())
                        == "ok:alice:Native:C" + std::to_string(c) + "_Q" + std::to_string(i))
                        passed.fetch_add(1, std::memory_order_relaxed);
                }
            });
        }
        for (auto & t : threads)
            t.join();
        EXPECT_EQ(passed.load(), CLIENTS * PER_CLIENT);
    }

    server.stop();
}

#endif

#endif
