#include <gtest/gtest.h>

#include <Common/Crypto/PurePQTLS.h>
#include <Common/Exception.h>
#include <Common/ZooKeeper/KeeperException.h>
#include <Common/ZooKeeper/QuasarClient.h>
#include <Common/ZooKeeper/QuasarWire.h>
#include <Common/ZooKeeper/ZooKeeperArgs.h>

#include <Poco/AutoPtr.h>
#include <Poco/DOM/DOMParser.h>
#include <Poco/Util/XMLConfiguration.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#if USE_SSL
#    include <openssl/evp.h>
#    include <openssl/ssl.h>
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <future>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

using namespace Coordination;

namespace
{

inline uint32_t getLE32(const uint8_t * p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

inline void putLE32(uint8_t * p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

#if USE_SSL

struct ValidatorKeys
{
    String node_id;
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> priv{nullptr, &EVP_PKEY_free};
    std::vector<uint8_t> raw_pub;
};

ValidatorKeys makeMLDSA65Validator(const String & id)
{
    ValidatorKeys v;
    v.node_id = id;
    v.priv.reset(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-DSA-65"));
    EXPECT_NE(v.priv, nullptr);
    size_t len = 0;
    EXPECT_EQ(EVP_PKEY_get_raw_public_key(v.priv.get(), nullptr, &len), 1);
    v.raw_pub.resize(len);
    EXPECT_EQ(EVP_PKEY_get_raw_public_key(v.priv.get(), v.raw_pub.data(), &len), 1);
    v.raw_pub.resize(len);
    return v;
}

/// Minimal in-process Pure-PQ ZAP Quasar mock server implementing the exact wire protocol of
/// hanzoai/ha/quasar/client_zap.go (0x39 ApplyBatch, 0x3A ReadLinearizable, 0x3B WatchSubscribe,
/// 0x3C WatchEvent, 0x3D ApplyReply) with real OpenSSL 3.5+ ML-KEM-1024 + ML-DSA-65 mTLS and
/// real FIPS 204 ML-DSA-65 signed QuasarCerts.
class MockQuasarZAPServer
{
public:
    MockQuasarZAPServer(DB::PurePQTLSConfig tls_cfg_, std::vector<ValidatorKeys> validators_)
        : tls_cfg(std::move(tls_cfg_))
        , validators(std::move(validators_))
    {
        if (tls_cfg.enabled)
            ssl_ctx = DB::createPurePQTLSServerContext(tls_cfg);

        listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
        EXPECT_GE(listen_fd, 0);
        int one = 1;
        ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        EXPECT_EQ(::bind(listen_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
        EXPECT_EQ(::listen(listen_fd, 16), 0);

        socklen_t slen = sizeof(addr);
        EXPECT_EQ(::getsockname(listen_fd, reinterpret_cast<sockaddr *>(&addr), &slen), 0);
        port = ntohs(addr.sin_port);

        nodes["/"] = "";
        server_thread = std::thread([this] { serveLoop(); });
    }

    ~MockQuasarZAPServer()
    {
        stop.store(true);
        if (listen_fd >= 0)
        {
            ::shutdown(listen_fd, SHUT_RDWR);
            ::close(listen_fd);
            listen_fd = -1;
        }
        if (server_thread.joinable())
            server_thread.join();
    }

    uint16_t getPort() const { return port; }
    void setTamperNextCert(bool v) { tamper_next_cert.store(v); }
    void setDelayNextApplyMs(int ms) { delay_next_apply_ms.store(ms); }

private:
    bool readExact(int fd, SSL * ssl, uint8_t * dst, size_t n)
    {
        size_t off = 0;
        while (off < n && !stop.load())
        {
            if (ssl)
            {
                int r = SSL_read(ssl, dst + off, static_cast<int>(n - off));
                if (r <= 0)
                    return false;
                off += static_cast<size_t>(r);
            }
            else
            {
                ssize_t r = ::recv(fd, dst + off, n - off, 0);
                if (r <= 0)
                    return false;
                off += static_cast<size_t>(r);
            }
        }
        return off == n;
    }

    bool writeFrame(int fd, SSL * ssl, std::mutex & wmu, std::span<const uint8_t> payload)
    {
        std::lock_guard lk(wmu);
        std::vector<uint8_t> buf(4 + payload.size());
        putLE32(buf.data(), static_cast<uint32_t>(payload.size()));
        std::memcpy(buf.data() + 4, payload.data(), payload.size());
        size_t off = 0;
        while (off < buf.size())
        {
            if (ssl)
            {
                int w = SSL_write(ssl, buf.data() + off, static_cast<int>(buf.size() - off));
                if (w <= 0)
                    return false;
                off += static_cast<size_t>(w);
            }
            else
            {
                ssize_t w = ::send(fd, buf.data() + off, buf.size() - off, 0);
                if (w <= 0)
                    return false;
                off += static_cast<size_t>(w);
            }
        }
        return true;
    }

    Hash32 computeStateHashLocked(uint64_t h)
    {
        Hash32 out{};
        for (size_t i = 0; i < 32; ++i)
            out[i] = static_cast<uint8_t>((h * 31u + i * 7u + nodes.size() + 1u) & 0xFFu);
        if (out[0] == 0)
            out[0] = 0xA5;
        return out;
    }

    QuasarCert signCertLocked(uint64_t ep, uint64_t h, const Hash32 & state_hash)
    {
        QuasarCert c;
        c.chain_id = 36963;
        c.epoch = ep;
        c.height = h;
        c.prev_hash = prev_hash;
        c.value_hash = state_hash;
        c.finality_digest.assign(state_hash.begin(), state_hash.end());
        c.aggregate_bls = {0xB1, 0x50, 0x01};

        for (const auto & v : validators)
        {
            auto sig = DB::signMLDSA65Message(v.priv.get(), c.finality_digest, DB::QUASAR_FIPS_MLDSA_CONTEXT);
            if (tamper_next_cert.exchange(false) && !sig.empty())
                sig[0] ^= 0xFF;
            c.mldsa_sigs[v.node_id] = std::move(sig);
        }
        prev_hash = state_hash;
        return c;
    }

    QuasarKeeperResp executeTreeOpLocked(const String & json_str, uint64_t h)
    {
        QuasarKeeperResp resp;
        resp.zxid = static_cast<int64_t>(h);
        resp.err = Error::ZOK;

        /// Minimal parser for mock tree ops matching quasarkeeper JSON.
        auto findStr = [&](const String & key, size_t start = 0) -> String
        {
            String pat = "\"" + key + "\":\"";
            auto pos = json_str.find(pat, start);
            if (pos == String::npos)
                return {};
            pos += pat.size();
            auto end = json_str.find('"', pos);
            return end == String::npos ? String{} : json_str.substr(pos, end - pos);
        };
        auto findInt = [&](const String & key, size_t start = 0) -> int64_t
        {
            String pat = "\"" + key + "\":";
            auto pos = json_str.find(pat, start);
            if (pos == String::npos)
                return 0;
            pos += pat.size();
            return std::stoll(json_str.substr(pos));
        };

        if (json_str.find("\"kind\":2") != String::npos)
            return resp;

        auto op = static_cast<OpNum>(findInt("op"));
        resp.op = op;
        String path = findStr("path");
        String data_b64 = findStr("data");
        String data;
        if (!data_b64.empty())
        {
            auto dec = base64Decode(data_b64);
            if (dec)
                data.assign(reinterpret_cast<const char *>(dec->data()), dec->size());
        }

        if (op == OpNum::Create || op == OpNum::Create2 || op == OpNum::CreateIfNotExists)
        {
            if (nodes.contains(path))
            {
                resp.err = (op == OpNum::CreateIfNotExists) ? Error::ZOK : Error::ZNODEEXISTS;
            }
            else
            {
                nodes[path] = data;
                resp.path_created = path;
            }
        }
        else if (op == OpNum::Set)
        {
            if (!nodes.contains(path))
                resp.err = Error::ZNONODE;
            else
            {
                nodes[path] = data;
                resp.stat.version = 1;
                resp.stat.dataLength = static_cast<int32_t>(data.size());
            }
        }
        else if (op == OpNum::Remove || op == OpNum::TryRemove)
        {
            if (nodes.erase(path) == 0 && op == OpNum::Remove)
                resp.err = Error::ZNONODE;
        }
        else if (op == OpNum::Get)
        {
            auto it = nodes.find(path);
            if (it == nodes.end())
                resp.err = Error::ZNONODE;
            else
            {
                resp.data = it->second;
                resp.stat.dataLength = static_cast<int32_t>(it->second.size());
            }
        }
        else if (op == OpNum::Exists)
        {
            auto it = nodes.find(path);
            if (it == nodes.end())
                resp.err = Error::ZNONODE;
            else
                resp.stat.dataLength = static_cast<int32_t>(it->second.size());
        }
        else if (op == OpNum::List || op == OpNum::FilteredList || op == OpNum::FilteredListWithStatsAndData)
        {
            if (!nodes.contains(path))
            {
                resp.err = Error::ZNONODE;
            }
            else
            {
                String prefix = path == "/" ? "/" : path + "/";
                for (const auto & [k, v] : nodes)
                {
                    if (k.starts_with(prefix) && k.size() > prefix.size())
                    {
                        String rest = k.substr(prefix.size());
                        if (rest.find('/') == String::npos)
                        {
                            resp.children.push_back(rest);
                            Stat st{};
                            st.dataLength = static_cast<int32_t>(v.size());
                            resp.child_stats.push_back(st);
                            resp.child_data.push_back(v);
                        }
                    }
                }
            }
        }
        else if (op == OpNum::Multi || op == OpNum::MultiRead)
        {
            auto sub_pos = json_str.find("\"sub_requests\":[");
            if (sub_pos != String::npos)
            {
                size_t cur = json_str.find('{', sub_pos);
                while (cur != String::npos)
                {
                    int depth = 0;
                    size_t end = cur;
                    for (; end < json_str.size(); ++end)
                    {
                        if (json_str[end] == '{') ++depth;
                        else if (json_str[end] == '}')
                        {
                            if (--depth == 0)
                                break;
                        }
                    }
                    if (end >= json_str.size())
                        break;
                    String sub_json = json_str.substr(cur, end - cur + 1);
                    resp.sub_resps.push_back(executeTreeOpLocked(sub_json, h));
                    size_t next_comma = json_str.find(',', end + 1);
                    size_t close_arr = json_str.find(']', end + 1);
                    if (next_comma == String::npos || next_comma > close_arr)
                        break;
                    cur = json_str.find('{', next_comma);
                }
            }
        }
        return resp;
    }

    void serveClient(int cfd)
    {
        DB::SSLPtr ssl;
        if (tls_cfg.enabled)
        {
            ssl.reset(SSL_new(ssl_ctx.get()));
            SSL_set_fd(ssl.get(), cfd);
            if (SSL_accept(ssl.get()) != 1)
            {
                ::close(cfd);
                return;
            }
            try
            {
                DB::verifyNegotiatedPurePQTLS(ssl.get(), tls_cfg, /*is_server=*/true);
            }
            catch (...)
            {
                ::close(cfd);
                return;
            }
        }

        std::mutex write_mu;
        /// 1. Read client ZAP NodeID handshake and send server NodeID handshake.
        uint8_t lbuf[4];
        if (!readExact(cfd, ssl.get(), lbuf, 4))
        {
            ::close(cfd);
            return;
        }
        uint32_t hs_len = getLE32(lbuf);
        std::vector<uint8_t> hs(hs_len);
        if (!readExact(cfd, ssl.get(), hs.data(), hs_len) || !decodeZAPNodeIDHandshake(hs).has_value())
        {
            ::close(cfd);
            return;
        }
        if (!writeFrame(cfd, ssl.get(), write_mu, encodeZAPNodeIDHandshake("quasar-mock-node-0")))
        {
            ::close(cfd);
            return;
        }

        std::atomic<bool> watch_subscribed{false};
        std::vector<std::thread> async_workers;

        while (!stop.load())
        {
            if (!readExact(cfd, ssl.get(), lbuf, 4))
                break;
            uint32_t flen = getLE32(lbuf);
            if (flen == 0 || flen > ZAP_MAX_FRAME_SIZE)
                break;
            std::vector<uint8_t> frame(flen);
            if (!readExact(cfd, ssl.get(), frame.data(), flen))
                break;

            uint32_t corr_id = 0;
            uint32_t flag = 0;
            std::span<const uint8_t> inner;
            if (!unwrapZAPCorrelated(frame, corr_id, flag, inner))
                continue;

            uint16_t op = 0;
            std::vector<uint8_t> payload;
            if (!decodeZAPRaw(inner, op, payload))
                continue;

            if (op == ZAP_OP_CLIENT_APPLY_BATCH)
            {
                uint64_t req_id = 0;
                bool include_cert = false;
                std::vector<std::vector<uint8_t>> items;
                bool ok = decodeQuasarApplyReq(payload, req_id, include_cert, items);

                /// Immediate correlated ack on 0x39.
                QuasarFinalizedAck ack{.ok = ok, .height = height.load(), .err = ok ? "" : "bad apply req"};
                auto ack_zap = encodeZAPRaw(ZAP_OP_CLIENT_APPLY_BATCH, encodeQuasarFinalizedAck(ack));
                writeFrame(cfd, ssl.get(), write_mu, wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_RESP, ack_zap));
                if (!ok)
                    continue;

                int delay_ms = delay_next_apply_ms.exchange(0);
                async_workers.emplace_back([this, cfd, ssl_raw = ssl.get(), &write_mu, &watch_subscribed, req_id, include_cert, items = std::move(items), delay_ms]()
                {
                    if (delay_ms > 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));

                    QuasarApplyResponse resp;
                    resp.req_id = req_id;
                    resp.ok = true;
                    QuasarWatchEvent wev;
                    bool push_watch = false;

                    {
                        std::lock_guard lk(tree_mu);
                        uint64_t h = ++height;
                        resp.epoch = 1;
                        resp.height = h;
                        for (const auto & item : items)
                        {
                            String s(reinterpret_cast<const char *>(item.data()), item.size());
                            auto kr = executeTreeOpLocked(s, h);
                            resp.results.push_back(QuasarResult{.data = encodeQuasarKeeperResponse(kr), .err = {}});
                        }
                        resp.state_hash = computeStateHashLocked(h);
                        if (include_cert)
                            resp.cert = signCertLocked(1, h, resp.state_hash);

                        if (watch_subscribed.load() && !items.empty())
                        {
                            wev.epoch = 1;
                            wev.height = h;
                            wev.state_hash = resp.state_hash;
                            wev.payload = items[0];
                            push_watch = true;
                        }
                    }

                    auto reply_zap = encodeZAPRaw(ZAP_OP_CLIENT_APPLY_REPLY, encodeQuasarApplyResp(resp));
                    writeFrame(cfd, ssl_raw, write_mu, reply_zap);

                    if (push_watch)
                    {
                        auto watch_zap = encodeZAPRaw(ZAP_OP_CLIENT_WATCH_EVENT, encodeQuasarWatchEvent(wev));
                        writeFrame(cfd, ssl_raw, write_mu, watch_zap);
                    }
                });
            }
            else if (op == ZAP_OP_CLIENT_READ_LINEARIZABLE)
            {
                QuasarReadResponse rresp;
                {
                    std::lock_guard lk(tree_mu);
                    uint64_t h = height.load();
                    String s(reinterpret_cast<const char *>(payload.data()), payload.size());
                    auto kr = executeTreeOpLocked(s, h);
                    rresp.ok = true;
                    rresp.epoch = 1;
                    rresp.height = h;
                    rresp.state_hash = computeStateHashLocked(h);
                    rresp.data = encodeQuasarKeeperResponse(kr);
                }
                auto rzap = encodeZAPRaw(ZAP_OP_CLIENT_READ_LINEARIZABLE, encodeQuasarReadResp(rresp));
                writeFrame(cfd, ssl.get(), write_mu, wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_RESP, rzap));
            }
            else if (op == ZAP_OP_CLIENT_WATCH_SUBSCRIBE)
            {
                watch_subscribed.store(!payload.empty() && payload[0] != 0);
                QuasarFinalizedAck ack{.ok = true, .height = height.load(), .err = {}};
                auto ack_zap = encodeZAPRaw(ZAP_OP_CLIENT_WATCH_SUBSCRIBE, encodeQuasarFinalizedAck(ack));
                writeFrame(cfd, ssl.get(), write_mu, wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_RESP, ack_zap));
            }
        }

        for (auto & t : async_workers)
            if (t.joinable())
                t.join();
        ::close(cfd);
    }

    void serveLoop()
    {
        std::vector<std::thread> client_threads;
        while (!stop.load())
        {
            pollfd pfd{.fd = listen_fd, .events = POLLIN, .revents = 0};
            if (::poll(&pfd, 1, 50) <= 0)
                continue;
            int cfd = ::accept(listen_fd, nullptr, nullptr);
            if (cfd < 0)
                continue;
            client_threads.emplace_back([this, cfd] { serveClient(cfd); });
        }
        for (auto & t : client_threads)
            if (t.joinable())
                t.join();
    }

    DB::PurePQTLSConfig tls_cfg;
    DB::SSLContextPtr ssl_ctx;
    std::vector<ValidatorKeys> validators;
    int listen_fd = -1;
    uint16_t port = 0;
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> height{0};
    std::atomic<bool> tamper_next_cert{false};
    std::atomic<int> delay_next_apply_ms{0};
    std::mutex tree_mu;
    std::map<String, String> nodes;
    Hash32 prev_hash{};
    std::thread server_thread;
};

#endif

} /// namespace

TEST(QuasarWire, ZAPFramingAndOpcodesMatchGoWireSpec)
{
    auto hs = encodeZAPNodeIDHandshake("datastore-node-0");
    ASSERT_EQ(hs.size(), ZAP_HEADER_SIZE + 64u);
    EXPECT_EQ(hs[0], 'Z');
    EXPECT_EQ(hs[1], 'A');
    EXPECT_EQ(hs[2], 'P');
    EXPECT_EQ(hs[3], 0);
    auto decoded_id = decodeZAPNodeIDHandshake(hs);
    ASSERT_TRUE(decoded_id.has_value());
    EXPECT_EQ(*decoded_id, "datastore-node-0");

    const std::vector<uint8_t> sample{0xDE, 0xAD, 0xBE, 0xEF};
    for (uint16_t op : {ZAP_OP_CLIENT_APPLY_BATCH, ZAP_OP_CLIENT_READ_LINEARIZABLE, ZAP_OP_CLIENT_WATCH_SUBSCRIBE, ZAP_OP_CLIENT_WATCH_EVENT, ZAP_OP_CLIENT_APPLY_REPLY})
    {
        auto raw = encodeZAPRaw(op, sample);
        uint16_t out_op = 0;
        std::vector<uint8_t> out_payload;
        ASSERT_TRUE(decodeZAPRaw(raw, out_op, out_payload));
        EXPECT_EQ(out_op, op);
        EXPECT_EQ(out_payload, sample);

        auto corr = wrapZAPCorrelated(42, ZAP_REQ_FLAG_REQ, raw);
        uint32_t out_corr = 0;
        uint32_t out_flag = 0;
        std::span<const uint8_t> inner;
        ASSERT_TRUE(unwrapZAPCorrelated(corr, out_corr, out_flag, inner));
        EXPECT_EQ(out_corr, 42u);
        EXPECT_EQ(out_flag, ZAP_REQ_FLAG_REQ);

        /// Uncorrelated push frame must NOT be misclassified as correlated.
        EXPECT_FALSE(unwrapZAPCorrelated(raw, out_corr, out_flag, inner));
    }
}

TEST(QuasarWire, ApplyReadWatchAndQuasarCertRoundTrip)
{
    QuasarCert cert;
    cert.chain_id = 36963;
    cert.epoch = 7;
    cert.height = 12345;
    cert.prev_hash.fill(0x11);
    cert.value_hash.fill(0x22);
    cert.finality_digest = {1, 2, 3, 4, 5, 6, 7, 8};
    cert.aggregate_bls = {0xAA, 0xBB, 0xCC};
    cert.mldsa_sigs["val-b"] = {0x02, 0x03};
    cert.mldsa_sigs["val-a"] = {0x01, 0x04};

    QuasarApplyResponse resp;
    resp.req_id = 999;
    resp.ok = true;
    resp.epoch = 7;
    resp.height = 12345;
    resp.state_hash.fill(0x33);
    resp.results.push_back(QuasarResult{.data = {'o', 'k'}, .err = {}});
    resp.cert = cert;

    auto enc = encodeQuasarApplyResp(resp);
    auto dec = decodeQuasarApplyResp(enc);
    ASSERT_TRUE(dec.has_value());
    EXPECT_EQ(*dec, resp);

    QuasarReadResponse rresp;
    rresp.ok = true;
    rresp.epoch = 7;
    rresp.height = 12345;
    rresp.state_hash.fill(0x44);
    rresp.data = {'v', 'a', 'l'};
    auto renc = encodeQuasarReadResp(rresp);
    auto rdec = decodeQuasarReadResp(renc);
    ASSERT_TRUE(rdec.has_value());
    EXPECT_EQ(*rdec, rresp);

    QuasarWatchEvent ev{.epoch = 7, .height = 12346, .state_hash = {}, .payload = {'e', 'v'}};
    ev.state_hash.fill(0x55);
    auto eenc = encodeQuasarWatchEvent(ev);
    auto edec = decodeQuasarWatchEvent(eenc);
    ASSERT_TRUE(edec.has_value());
    EXPECT_EQ(*edec, ev);
}

TEST(QuasarWire, ConfigParsesProtocolZapPQAndQuasarSection)
{
    Poco::XML::DOMParser dom_parser;
    Poco::AutoPtr<Poco::XML::Document> document = dom_parser.parseString(R"(<datastore>
        <zookeeper>
            <protocol>zap+pq</protocol>
            <node>
                <host>quasar-0.svc</host>
                <port>9182</port>
            </node>
            <quasar_zap>
                <pure_pq>true</pure_pq>
                <quorum_threshold>2</quorum_threshold>
                <verify_cert>true</verify_cert>
                <verify_state_hash>true</verify_state_hash>
                <validators>
                    <validator>
                        <id>node-0</id>
                        <mldsa_pub_key_hex>deadbeef</mldsa_pub_key_hex>
                    </validator>
                </validators>
            </quasar_zap>
        </zookeeper>
    </datastore>)");
    Poco::AutoPtr<Poco::Util::XMLConfiguration> cfg(new Poco::Util::XMLConfiguration(document));

    zkutil::ZooKeeperArgs args(*cfg, "zookeeper");
    EXPECT_TRUE(args.usesQuasarZAP());
    EXPECT_EQ(args.protocol, "zap+pq");
    EXPECT_TRUE(args.quasar_zap.tls.enabled);
    EXPECT_TRUE(args.quasar_zap.tls.pure_pq);
    EXPECT_EQ(args.quasar_zap.quorum_threshold, 2u);
    ASSERT_TRUE(args.quasar_zap.validator_mldsa_pubkeys.contains("node-0"));
    EXPECT_EQ(args.quasar_zap.validator_mldsa_pubkeys["node-0"], (std::vector<uint8_t>{0xDE, 0xAD, 0xBE, 0xEF}));
}

#if USE_SSL

TEST(QuasarClient, PurePQMtlsCrudMultiPipeliningWatchesAndCertVerify)
{
    auto pki = DB::generateEphemeralPurePQPKI("localhost", "datastore-quasar-client");

    std::vector<ValidatorKeys> vals;
    vals.push_back(makeMLDSA65Validator("quasar-0"));
    vals.push_back(makeMLDSA65Validator("quasar-1"));

    std::map<String, std::vector<uint8_t>> val_pubkeys;
    for (const auto & v : vals)
        val_pubkeys[v.node_id] = v.raw_pub;

    DB::PurePQTLSConfig srv_tls;
    srv_tls.enabled = true;
    srv_tls.pure_pq = true;
    srv_tls.require_client_cert = true;
    srv_tls.cert_pem = pki.server_cert_pem;
    srv_tls.key_pem = pki.server_key_pem;
    srv_tls.ca_pem = pki.ca_cert_pem;

    MockQuasarZAPServer server(srv_tls, std::move(vals));

    zkutil::ZooKeeperArgs args;
    args.protocol = "zap+pq";
    args.implementation = "quasar_zap";
    args.connection_timeout_ms = 5000;
    args.operation_timeout_ms = 5000;
    args.quasar_zap.tls.enabled = true;
    args.quasar_zap.tls.pure_pq = true;
    args.quasar_zap.tls.require_client_cert = true;
    args.quasar_zap.tls.cert_pem = pki.client_cert_pem;
    args.quasar_zap.tls.key_pem = pki.client_key_pem;
    args.quasar_zap.tls.ca_pem = pki.ca_cert_pem;
    args.quasar_zap.tls.server_name = "localhost";
    args.quasar_zap.include_cert = true;
    args.quasar_zap.verify_cert = true;
    args.quasar_zap.verify_state_hash = true;
    args.quasar_zap.quorum_threshold = 2;
    args.quasar_zap.validator_mldsa_pubkeys = val_pubkeys;

    zkutil::ShuffleHosts hosts;
    zkutil::ShuffleHost h;
    h.host = "127.0.0.1:" + std::to_string(server.getPort());
    h.original_index = 0;
    hosts.push_back(h);

    QuasarClient client(hosts, args);
    ASSERT_FALSE(client.isExpired());
    EXPECT_EQ(client.getConnectedPeerID(), "quasar-mock-node-0");
    ASSERT_TRUE(client.getNegotiatedTLSInfo().has_value());
    EXPECT_EQ(client.getNegotiatedTLSInfo()->protocol, "TLSv1.3");
    EXPECT_TRUE(DB::isAllowedPQGroupName(client.getNegotiatedTLSInfo()->group_name, /*pure_pq_only=*/true));
    EXPECT_EQ(client.getNegotiatedTLSInfo()->peer_pubkey_alg, "ML-DSA-65");

    /// 1. Create + Get + Set + Watch delivery over Pure-PQ ZAP.
    {
        std::promise<CreateResponse> p;
        client.create("/alpha", "hello-pq", false, false, {}, [&](const CreateResponse & r) { p.set_value(r); });
        auto res = p.get_future().get();
        EXPECT_EQ(res.error, Error::ZOK);
        EXPECT_EQ(res.path_created, "/alpha");
        ASSERT_TRUE(client.getLastVerifiedCert().has_value());
        EXPECT_EQ(client.getLastVerifiedCert()->mldsa_sigs.size(), 2u);
    }

    std::promise<WatchResponse> watch_promise;
    auto watch_cb = std::make_shared<WatchCallback>([&](const WatchResponse & wr) { watch_promise.set_value(wr); });

    {
        std::promise<GetResponse> p;
        client.get("/alpha", [&](const GetResponse & r) { p.set_value(r); }, WatchCallbackPtrOrEventPtr(watch_cb));
        auto res = p.get_future().get();
        EXPECT_EQ(res.error, Error::ZOK);
        EXPECT_EQ(res.data, "hello-pq");
    }

    {
        std::promise<SetResponse> p;
        client.set("/alpha", "updated-pq", -1, [&](const SetResponse & r) { p.set_value(r); });
        auto res = p.get_future().get();
        EXPECT_EQ(res.error, Error::ZOK);
    }

    /// Push 0x3C WatchEvent must fire our watch with Event::CHANGED.
    auto wf = watch_promise.get_future();
    ASSERT_EQ(wf.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    auto wr = wf.get();
    EXPECT_EQ(wr.type, Event::CHANGED);
    EXPECT_EQ(wr.path, "/alpha");

    /// 2. 1-RTT batched Multi (Create + Set atomically in one 0x39 ApplyBatch).
    {
        Requests ops;
        auto c1 = std::make_shared<CreateRequest>();
        c1->path = "/m1";
        c1->data = "v1";
        auto c2 = std::make_shared<CreateRequest>();
        c2->path = "/m2";
        c2->data = "v2";
        ops.push_back(c1);
        ops.push_back(c2);

        std::promise<MultiResponse> p;
        client.multi(ops, [&](const MultiResponse & r) { p.set_value(r); });
        auto mres = p.get_future().get();
        EXPECT_EQ(mres.error, Error::ZOK);
        ASSERT_EQ(mres.responses.size(), 2u);
        EXPECT_EQ(mres.responses[0]->error, Error::ZOK);
        EXPECT_EQ(mres.responses[1]->error, Error::ZOK);
    }

    /// 3. Concurrent pipelined writes on ONE Pure-PQ ZAP connection (zero HOL blocking).
    {
        constexpr int N = 24;
        std::vector<std::promise<CreateResponse>> promises(N);
        std::vector<std::thread> threads;
        for (int i = 0; i < N; ++i)
        {
            threads.emplace_back([&, i]()
            {
                client.create("/pipe-" + std::to_string(i), "val-" + std::to_string(i), false, false, {}, [&, i](const CreateResponse & r)
                {
                    promises[i].set_value(r);
                });
            });
        }
        for (auto & t : threads)
            t.join();
        for (int i = 0; i < N; ++i)
        {
            auto r = promises[i].get_future().get();
            EXPECT_EQ(r.error, Error::ZOK);
        }
    }

    /// 4. Tampered ML-DSA-65 QuasarCert MUST fail closed with ZDATAINCONSISTENCY!
    {
        server.setTamperNextCert(true);
        std::promise<CreateResponse> p;
        client.create("/tampered", "bad", false, false, {}, [&](const CreateResponse & r) { p.set_value(r); });
        auto res = p.get_future().get();
        EXPECT_EQ(res.error, Error::ZDATAINCONSISTENCY);
    }

    client.finalize("test complete");
    EXPECT_TRUE(client.isExpired());
}

TEST(QuasarClient, FailClosedRejectsClassicalP256Server)
{
    /// Classical P-256 server must be rejected fail-closed by Pure-PQ QuasarClient.
    auto p256 = DB::generateEphemeralClassicalP256PKI("localhost", "p256-client");
    auto pq = DB::generateEphemeralPurePQPKI("localhost", "pq-client");

    /// Classical P-256 config must already be rejected at config validation!
    DB::PurePQTLSConfig bad_cfg;
    bad_cfg.enabled = true;
    bad_cfg.pure_pq = true;
    bad_cfg.groups_override = "P-256";
    bad_cfg.cert_pem = p256.server_cert_pem;
    bad_cfg.key_pem = p256.server_key_pem;
    bad_cfg.ca_pem = p256.ca_cert_pem;
    EXPECT_THROW(DB::validatePurePQTLSConfig(bad_cfg, true), DB::Exception);

    /// Even with MLKEM1024 group, loading a classical P-256 certificate fails closed in pure_pq mode!
    bad_cfg.groups_override.clear();
    EXPECT_THROW(DB::createPurePQTLSServerContext(bad_cfg), DB::Exception);

    /// And a server using classical P-256 raw OpenSSL fails handshake with Pure-PQ QuasarClient.
    SSL_CTX * raw_p256_ctx = SSL_CTX_new(TLS_server_method());
    ASSERT_NE(raw_p256_ctx, nullptr);
    BIO * cbio = BIO_new_mem_buf(p256.server_cert_pem.data(), static_cast<int>(p256.server_cert_pem.size()));
    X509 * cert = PEM_read_bio_X509(cbio, nullptr, nullptr, nullptr);
    BIO_free(cbio);
    BIO * kbio = BIO_new_mem_buf(p256.server_key_pem.data(), static_cast<int>(p256.server_key_pem.size()));
    EVP_PKEY * key = PEM_read_bio_PrivateKey(kbio, nullptr, nullptr, nullptr);
    BIO_free(kbio);
    SSL_CTX_use_certificate(raw_p256_ctx, cert);
    SSL_CTX_use_PrivateKey(raw_p256_ctx, key);
    SSL_CTX_set1_groups_list(raw_p256_ctx, "P-256");
    X509_free(cert);
    EVP_PKEY_free(key);

    int lfd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ASSERT_EQ(::bind(lfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
    ASSERT_EQ(::listen(lfd, 4), 0);
    socklen_t slen = sizeof(addr);
    ASSERT_EQ(::getsockname(lfd, reinterpret_cast<sockaddr *>(&addr), &slen), 0);
    uint16_t port = ntohs(addr.sin_port);

    std::thread srv([&]()
    {
        int cfd = ::accept(lfd, nullptr, nullptr);
        if (cfd >= 0)
        {
            SSL * s = SSL_new(raw_p256_ctx);
            SSL_set_fd(s, cfd);
            SSL_accept(s);
            SSL_free(s);
            ::close(cfd);
        }
    });

    zkutil::ZooKeeperArgs args;
    args.protocol = "zap+pq";
    args.connection_timeout_ms = 2000;
    args.quasar_zap.tls.enabled = true;
    args.quasar_zap.tls.pure_pq = true;
    args.quasar_zap.tls.require_client_cert = true;
    args.quasar_zap.tls.cert_pem = pq.client_cert_pem;
    args.quasar_zap.tls.key_pem = pq.client_key_pem;
    args.quasar_zap.tls.ca_pem = pq.ca_cert_pem;

    zkutil::ShuffleHosts hosts;
    zkutil::ShuffleHost h;
    h.host = "127.0.0.1:" + std::to_string(port);
    h.original_index = 0;
    hosts.push_back(h);

    EXPECT_THROW((QuasarClient(hosts, args)), std::exception);

    srv.join();
    ::close(lfd);
    SSL_CTX_free(raw_p256_ctx);
}

TEST(QuasarClient, MultiErrorPathsPopulateResponsesToRequestSize)
{
    auto pki = DB::generateEphemeralPurePQPKI("localhost", "datastore-quasar-multi-err");

    std::vector<ValidatorKeys> vals;
    vals.push_back(makeMLDSA65Validator("quasar-0"));
    std::map<String, std::vector<uint8_t>> val_pubkeys;
    for (const auto & v : vals)
        val_pubkeys[v.node_id] = v.raw_pub;

    DB::PurePQTLSConfig srv_tls;
    srv_tls.enabled = true;
    srv_tls.pure_pq = true;
    srv_tls.require_client_cert = true;
    srv_tls.cert_pem = pki.server_cert_pem;
    srv_tls.key_pem = pki.server_key_pem;
    srv_tls.ca_pem = pki.ca_cert_pem;

    MockQuasarZAPServer server(srv_tls, std::move(vals));

    zkutil::ZooKeeperArgs args;
    args.protocol = "zap+pq";
    args.implementation = "quasar_zap";
    args.connection_timeout_ms = 5000;
    args.operation_timeout_ms = 5000;
    args.quasar_zap.tls.enabled = true;
    args.quasar_zap.tls.pure_pq = true;
    args.quasar_zap.tls.require_client_cert = true;
    args.quasar_zap.tls.cert_pem = pki.client_cert_pem;
    args.quasar_zap.tls.key_pem = pki.client_key_pem;
    args.quasar_zap.tls.ca_pem = pki.ca_cert_pem;
    args.quasar_zap.tls.server_name = "localhost";
    args.quasar_zap.include_cert = true;
    args.quasar_zap.verify_cert = true;
    args.quasar_zap.verify_state_hash = true;
    args.quasar_zap.quorum_threshold = 1;
    args.quasar_zap.validator_mldsa_pubkeys = val_pubkeys;

    zkutil::ShuffleHosts hosts;
    zkutil::ShuffleHost h;
    h.host = "127.0.0.1:" + std::to_string(server.getPort());
    h.original_index = 0;
    hosts.push_back(h);

    QuasarClient client(hosts, args);

    /// 1. Null sub-request early error path must still populate responses to requests.size().
    {
        Requests bad_ops;
        auto c1 = std::make_shared<CreateRequest>();
        c1->path = "/bad1";
        bad_ops.push_back(c1);
        bad_ops.push_back(nullptr);
        bad_ops.push_back(c1);

        std::promise<MultiResponse> p;
        client.multi(bad_ops, [&](const MultiResponse & r) { p.set_value(r); });
        auto mres = p.get_future().get();
        EXPECT_EQ(mres.error, Error::ZBADARGUMENTS);
        ASSERT_EQ(mres.responses.size(), bad_ops.size());
        for (const auto & sub : mres.responses)
        {
            ASSERT_NE(sub, nullptr);
            EXPECT_EQ(sub->error, Error::ZBADARGUMENTS);
        }
    }

    /// 2. In-flight write multi failed by finalize() must populate responses to requests.size().
    {
        server.setDelayNextApplyMs(400);
        Requests ops;
        auto c1 = std::make_shared<CreateRequest>();
        c1->path = "/inflight1";
        auto chk = std::make_shared<CheckRequest>();
        chk->path = "/";
        chk->version = -1;
        ops.push_back(c1);
        ops.push_back(chk);

        std::promise<MultiResponse> p;
        client.multi(ops, [&](const MultiResponse & r) { p.set_value(r); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        client.finalize("disconnect mid-multi");

        auto mres = p.get_future().get();
        EXPECT_NE(mres.error, Error::ZOK);
        ASSERT_EQ(mres.responses.size(), ops.size());
        for (const auto & sub : mres.responses)
        {
            ASSERT_NE(sub, nullptr);
            EXPECT_EQ(sub->error, mres.error);
        }
    }

    /// 3. Write and read multi on an already-expired session must populate responses to requests.size().
    {
        Requests write_ops;
        auto c1 = std::make_shared<CreateRequest>();
        c1->path = "/expired1";
        auto chk = std::make_shared<CheckRequest>();
        chk->path = "/";
        write_ops.push_back(c1);
        write_ops.push_back(chk);

        std::promise<MultiResponse> wp;
        client.multi(write_ops, [&](const MultiResponse & r) { wp.set_value(r); });
        auto wres = wp.get_future().get();
        EXPECT_EQ(wres.error, Error::ZSESSIONEXPIRED);
        ASSERT_EQ(wres.responses.size(), write_ops.size());
        for (const auto & sub : wres.responses)
        {
            ASSERT_NE(sub, nullptr);
            EXPECT_EQ(sub->error, Error::ZSESSIONEXPIRED);
        }

        Requests read_ops;
        auto g1 = std::make_shared<GetRequest>();
        g1->path = "/";
        auto e1 = std::make_shared<ExistsRequest>();
        e1->path = "/";
        read_ops.push_back(g1);
        read_ops.push_back(e1);

        std::promise<MultiResponse> rp;
        client.multi(read_ops, [&](const MultiResponse & r) { rp.set_value(r); });
        auto rres = rp.get_future().get();
        EXPECT_EQ(rres.error, Error::ZSESSIONEXPIRED);
        ASSERT_EQ(rres.responses.size(), read_ops.size());
        for (const auto & sub : rres.responses)
        {
            ASSERT_NE(sub, nullptr);
            EXPECT_EQ(sub->error, Error::ZSESSIONEXPIRED);
        }
    }
}

TEST(QuasarClient, BootstrapSessionTimeoutDoesNotUseAfterReturn)
{
    auto pki = DB::generateEphemeralPurePQPKI("localhost", "datastore-quasar-timeout");

    std::vector<ValidatorKeys> vals;
    vals.push_back(makeMLDSA65Validator("quasar-0"));
    std::map<String, std::vector<uint8_t>> val_pubkeys;
    for (const auto & v : vals)
        val_pubkeys[v.node_id] = v.raw_pub;

    DB::PurePQTLSConfig srv_tls;
    srv_tls.enabled = true;
    srv_tls.pure_pq = true;
    srv_tls.require_client_cert = true;
    srv_tls.cert_pem = pki.server_cert_pem;
    srv_tls.key_pem = pki.server_key_pem;
    srv_tls.ca_pem = pki.ca_cert_pem;

    MockQuasarZAPServer server(srv_tls, std::move(vals));
    server.setDelayNextApplyMs(500);

    zkutil::ZooKeeperArgs args;
    args.protocol = "zap+pq";
    args.implementation = "quasar_zap";
    args.connection_timeout_ms = 120;
    args.operation_timeout_ms = 500;
    args.quasar_zap.tls.enabled = true;
    args.quasar_zap.tls.pure_pq = true;
    args.quasar_zap.tls.require_client_cert = true;
    args.quasar_zap.tls.cert_pem = pki.client_cert_pem;
    args.quasar_zap.tls.key_pem = pki.client_key_pem;
    args.quasar_zap.tls.ca_pem = pki.ca_cert_pem;
    args.quasar_zap.tls.server_name = "localhost";
    args.quasar_zap.include_cert = true;
    args.quasar_zap.verify_cert = true;
    args.quasar_zap.verify_state_hash = true;
    args.quasar_zap.quorum_threshold = 1;
    args.quasar_zap.validator_mldsa_pubkeys = val_pubkeys;

    zkutil::ShuffleHosts hosts;
    zkutil::ShuffleHost h;
    h.host = "127.0.0.1:" + std::to_string(server.getPort());
    h.original_index = 0;
    hosts.push_back(h);

    /// Session creation times out, unwinds bootstrapSessionAndWatches(), and constructor catch
    /// calls finalize() -> failAllPendingAndWatches() which invokes the pending callback on
    /// callback_thread. With shared_ptr wait state this must throw cleanly without stack UAF.
    bool caught_timeout = false;
    try
    {
        QuasarClient client(hosts, args);
    }
    catch (const zkutil::KeeperException & e)
    {
        caught_timeout = (e.code == Error::ZOPERATIONTIMEOUT);
    }
    EXPECT_TRUE(caught_timeout);
}

#endif
