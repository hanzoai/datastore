#include <Common/ZooKeeper/QuasarClient.h>
#include <Common/ZooKeeper/KeeperException.h>
#include <Common/Exception.h>
#include <Common/setThreadName.h>

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <random>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#if USE_SSL
#    include <openssl/err.h>
#    include <openssl/ssl.h>
#endif

namespace DB::ErrorCodes
{
    extern const int NOT_IMPLEMENTED;
}

namespace Coordination
{

namespace
{

inline void putLE32(uint8_t * p, uint32_t v)
{
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline uint32_t getLE32(const uint8_t * p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

inline Int64 steadyNowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

String parentPathOf(const String & path)
{
    auto pos = path.rfind('/');
    if (pos == String::npos || pos == 0)
        return "/";
    return path.substr(0, pos);
}

bool isAllZeroHash(const Hash32 & h)
{
    for (uint8_t b : h)
        if (b != 0)
            return false;
    return true;
}

std::pair<String, String> splitHostPort(std::string_view input)
{
    if (input.starts_with("zap+pq://"))
        input.remove_prefix(9);
    else if (input.starts_with("zap://"))
        input.remove_prefix(6);
    else if (input.starts_with("secure://"))
        input.remove_prefix(9);

    if (!input.empty() && input.front() == '[')
    {
        auto close = input.find(']');
        if (close != std::string_view::npos)
        {
            String host(input.substr(1, close - 1));
            String port = (close + 2 <= input.size() && input[close + 1] == ':')
                ? String(input.substr(close + 2))
                : "9182";
            return {host, port};
        }
    }
    auto colon = input.rfind(':');
    if (colon == std::string_view::npos)
        return {String(input), "9182"};
    return {String(input.substr(0, colon)), String(input.substr(colon + 1))};
}

void setNonBlocking(int fd, bool non_blocking)
{
    int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return;
    if (non_blocking)
        ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    else
        ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
}

bool waitFdReady(int fd, short events, int timeout_ms)
{
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = events;
    while (true)
    {
        int rc = ::poll(&pfd, 1, timeout_ms);
        if (rc > 0)
            return (pfd.revents & (events | POLLERR | POLLHUP)) != 0;
        if (rc == 0)
            return false;
        if (errno != EINTR)
            return false;
    }
}

bool writeAllSync(int fd, void * ssl_ptr, std::span<const uint8_t> data, int timeout_ms)
{
    size_t offset = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, timeout_ms));
    while (offset < data.size())
    {
        auto rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (rem_ms <= 0)
            return false;

#if USE_SSL
        if (ssl_ptr)
        {
            auto * ssl = static_cast<SSL *>(ssl_ptr);
            int n = SSL_write(ssl, data.data() + offset, static_cast<int>(data.size() - offset));
            if (n > 0)
            {
                offset += static_cast<size_t>(n);
                continue;
            }
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ)
            {
                if (!waitFdReady(fd, POLLIN, rem_ms))
                    return false;
                continue;
            }
            if (err == SSL_ERROR_WANT_WRITE)
            {
                if (!waitFdReady(fd, POLLOUT, rem_ms))
                    return false;
                continue;
            }
            return false;
        }
#endif
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t n = ::send(fd, data.data() + offset, data.size() - offset, flags);
        if (n > 0)
        {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n < 0 && (errno == EINTR))
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        {
            if (!waitFdReady(fd, POLLOUT, rem_ms))
                return false;
            continue;
        }
        return false;
    }
    return true;
}

bool readExactSync(int fd, void * ssl_ptr, std::span<uint8_t> out, int timeout_ms)
{
    size_t offset = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::max(100, timeout_ms));
    while (offset < out.size())
    {
        auto rem_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
        if (rem_ms <= 0)
            return false;

#if USE_SSL
        if (ssl_ptr)
        {
            auto * ssl = static_cast<SSL *>(ssl_ptr);
            int n = SSL_read(ssl, out.data() + offset, static_cast<int>(out.size() - offset));
            if (n > 0)
            {
                offset += static_cast<size_t>(n);
                continue;
            }
            int err = SSL_get_error(ssl, n);
            if (err == SSL_ERROR_WANT_READ)
            {
                if (!waitFdReady(fd, POLLIN, rem_ms))
                    return false;
                continue;
            }
            if (err == SSL_ERROR_WANT_WRITE)
            {
                if (!waitFdReady(fd, POLLOUT, rem_ms))
                    return false;
                continue;
            }
            return false;
        }
#endif
        ssize_t n = ::recv(fd, out.data() + offset, out.size() - offset, 0);
        if (n > 0)
        {
            offset += static_cast<size_t>(n);
            continue;
        }
        if (n == 0)
            return false;
        if (errno == EINTR)
            continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
        {
            if (!waitFdReady(fd, POLLIN, rem_ms))
                return false;
            continue;
        }
        return false;
    }
    return true;
}

bool isReadOnlyOp(OpNum op)
{
    switch (op)
    {
        case OpNum::Exists:
        case OpNum::Get:
        case OpNum::List:
        case OpNum::SimpleList:
        case OpNum::FilteredList:
        case OpNum::FilteredListWithStatsAndData:
        case OpNum::ListRecursive:
        case OpNum::ListWithOptions:
        case OpNum::Check:
        case OpNum::CheckNotExists:
        case OpNum::CheckStat:
        case OpNum::GetACL:
        case OpNum::Sync:
            return true;
        default:
            return false;
    }
}

ResponsePtr makeTypedSubResponse(const QuasarKeeperResp & sr, const String & chroot)
{
    auto strip = [&chroot](const String & p) -> String
    {
        if (chroot.empty() || !p.starts_with(chroot))
            return p;
        String res = p.substr(chroot.size());
        return res.empty() ? "/" : res;
    };

    if (sr.op == OpNum::Error)
    {
        auto r = std::make_shared<ErrorResponse>();
        r->error = sr.err;
        r->zxid = sr.zxid;
        return r;
    }

    switch (sr.op)
    {
        case OpNum::Create:
        case OpNum::Create2:
        case OpNum::CreateIfNotExists:
        case OpNum::CreateContainer:
        case OpNum::CreateTTL:
        {
            auto r = std::make_shared<CreateResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->path_created = strip(sr.path_created);
            return r;
        }
        case OpNum::Remove:
        case OpNum::TryRemove:
        {
            auto r = std::make_shared<RemoveResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            return r;
        }
        case OpNum::RemoveRecursive:
        {
            auto r = std::make_shared<RemoveRecursiveResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            return r;
        }
        case OpNum::Set:
        {
            auto r = std::make_shared<SetResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->stat = sr.stat;
            return r;
        }
        case OpNum::Check:
        case OpNum::CheckNotExists:
        case OpNum::CheckStat:
        {
            auto r = std::make_shared<CheckResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            return r;
        }
        case OpNum::Get:
        {
            auto r = std::make_shared<GetResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->data = sr.data;
            r->stat = sr.stat;
            return r;
        }
        case OpNum::Exists:
        {
            auto r = std::make_shared<ExistsResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->stat = sr.stat;
            return r;
        }
        case OpNum::List:
        case OpNum::SimpleList:
        case OpNum::FilteredList:
        case OpNum::FilteredListWithStatsAndData:
        {
            auto r = std::make_shared<ListResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->names = sr.children;
            r->stat = sr.stat;
            r->stats = sr.child_stats;
            r->data = sr.child_data;
            return r;
        }
        case OpNum::GetACL:
        {
            auto r = std::make_shared<GetACLResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->acl = sr.acls;
            r->stat = sr.stat;
            return r;
        }
        case OpNum::Sync:
        {
            auto r = std::make_shared<SyncResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            r->path = strip(sr.sync_path);
            return r;
        }
        default:
        {
            auto r = std::make_shared<ErrorResponse>();
            r->error = sr.err;
            r->zxid = sr.zxid;
            return r;
        }
    }
}

void padMultiErrorResponses(MultiResponse & resp, size_t expected_size, Error err, int64_t zxid = 0)
{
    if (resp.responses.size() >= expected_size)
        return;

    const Error pad_err = (err == Error::ZOK) ? Error::ZMARSHALLINGERROR : err;
    if (resp.error == Error::ZOK)
        resp.error = pad_err;

    resp.responses.reserve(expected_size);
    while (resp.responses.size() < expected_size)
    {
        auto sub = std::make_shared<ErrorResponse>();
        sub->error = pad_err;
        sub->zxid = zxid;
        resp.responses.push_back(std::move(sub));
    }
}

} /// namespace

QuasarClient::QuasarClient(
    const zkutil::ShuffleHosts & nodes,
    const zkutil::ZooKeeperArgs & args_)
    : args(args_)
{
    /// Match quasarkeeper::KeeperFeatureFlagsBytes() ({0xFF, 0xE0}).
    keeper_feature_flags.setFeatureFlags(std::string("\xFF\xE0", 2));

    if (::pipe(wakeup_pipe) != 0)
        throw KeeperException::fromMessage(Error::ZSYSTEMERROR, "QuasarClient: failed to create wakeup pipe");
    setNonBlocking(wakeup_pipe[0], true);
    setNonBlocking(wakeup_pipe[1], true);

    try
    {
        connectToAnyNode(nodes);
        callback_thread = std::thread([this] { callbackThreadLoop(); });
        io_thread = std::thread([this] { ioThreadLoop(); });
        bootstrapSessionAndWatches();
    }
    catch (...)
    {
        finalize("QuasarClient initialization failed");
        if (io_thread.joinable())
            io_thread.join();
        if (callback_thread.joinable())
            callback_thread.join();
        {
            std::lock_guard lock(state_mu);
            closeTransportLocked();
        }
        if (wakeup_pipe[0] >= 0) { ::close(wakeup_pipe[0]); wakeup_pipe[0] = -1; }
        if (wakeup_pipe[1] >= 0) { ::close(wakeup_pipe[1]); wakeup_pipe[1] = -1; }
        throw;
    }
}

QuasarClient::~QuasarClient()
{
    try
    {
        finalize("QuasarClient destroyed");
    }
    catch (...)
    {
    }
    if (io_thread.joinable())
        io_thread.join();
    if (callback_thread.joinable())
        callback_thread.join();
    {
        std::lock_guard lock(state_mu);
        closeTransportLocked();
    }
    if (wakeup_pipe[0] >= 0) { ::close(wakeup_pipe[0]); wakeup_pipe[0] = -1; }
    if (wakeup_pipe[1] >= 0) { ::close(wakeup_pipe[1]); wakeup_pipe[1] = -1; }
}

silk::FiberEvent & QuasarClient::getExpiredEvent()
{
#if USE_SILK
    return expired_event;
#else
    throw DB::Exception(DB::ErrorCodes::NOT_IMPLEMENTED, "QuasarClient: waiting on FiberEvent requires USE_SILK");
#endif
}

std::optional<int8_t> QuasarClient::getConnectedNodeIdx() const
{
    std::lock_guard lock(state_mu);
    return connected_node_idx;
}

String QuasarClient::getConnectedHostPort() const
{
    std::lock_guard lock(state_mu);
    return connected_host_port;
}

Hash32 QuasarClient::getLastStateHash() const
{
    std::lock_guard lock(state_mu);
    return last_state_hash;
}

std::optional<QuasarCert> QuasarClient::getLastVerifiedCert() const
{
    std::lock_guard lock(state_mu);
    return last_verified_cert;
}

std::optional<DB::PurePQHandshakeInfo> QuasarClient::getNegotiatedTLSInfo() const
{
    std::lock_guard lock(state_mu);
    return tls_info;
}

String QuasarClient::getConnectedPeerID() const
{
    std::lock_guard lock(state_mu);
    return connected_peer_id;
}

void QuasarClient::connectToAnyNode(const zkutil::ShuffleHosts & nodes)
{
    if (nodes.empty())
        throw KeeperException::fromMessage(Error::ZBADARGUMENTS, "QuasarClient: no Quasar ZAP nodes configured");

    String last_error;
    for (const auto & node : nodes)
    {
        try
        {
            connectToHost(node.host, static_cast<int8_t>(node.original_index));
            return;
        }
        catch (const std::exception & e)
        {
            last_error = e.what();
            std::lock_guard lock(state_mu);
            closeTransportLocked();
        }
    }
    throw KeeperException(
        Error::ZCONNECTIONLOSS,
        "QuasarClient: failed to connect to any Quasar ZAP node (last error: {})",
        last_error);
}

void QuasarClient::connectToHost(const String & host_port, int8_t original_index)
{
    const auto [host, port] = splitHostPort(host_port);
    const int timeout_ms = std::max(100, args.connection_timeout_ms);

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo * res = nullptr;
    int gai = ::getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
    if (gai != 0 || !res)
        throw KeeperException(Error::ZCONNECTIONLOSS, "QuasarClient: DNS lookup failed for {}:{} ({})", host, port, ::gai_strerror(gai));

    int fd = -1;
    for (addrinfo * rp = res; rp != nullptr; rp = rp->ai_next)
    {
        fd = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (fd < 0)
            continue;

        setNonBlocking(fd, true);
        int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
        ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        int rc = ::connect(fd, rp->ai_addr, rp->ai_addrlen);
        if (rc == 0)
            break;
        if (errno == EINPROGRESS && waitFdReady(fd, POLLOUT, timeout_ms))
        {
            int so_err = 0;
            socklen_t len = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &len) == 0 && so_err == 0)
                break;
        }
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);

    if (fd < 0)
        throw KeeperException(Error::ZCONNECTIONLOSS, "QuasarClient: TCP connect failed to {}:{}", host, port);

    sock_fd = fd;

    /// Fail-closed Pure-PQ mTLS 1.3 handshake when TLS is enabled (default for zap+pq).
    const bool use_tls = args.quasar_zap.tls.enabled || host_port.starts_with("zap+pq://") || host_port.starts_with("secure://");
    void * active_ssl = nullptr;
    if (use_tls)
    {
#if USE_SSL
        auto tls_cfg = args.quasar_zap.tls;
        tls_cfg.enabled = true;
        ssl_ctx = DB::createPurePQTLSClientContext(tls_cfg);
        ssl.reset(SSL_new(ssl_ctx.get()));
        if (!ssl)
            throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: SSL_new failed");

        const String sni = !tls_cfg.server_name.empty() ? tls_cfg.server_name : host;
        if (!sni.empty())
            SSL_set_tlsext_host_name(ssl.get(), sni.c_str());

        if (SSL_set_fd(ssl.get(), sock_fd) != 1)
            throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: SSL_set_fd failed");

        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true)
        {
            int rc = SSL_connect(ssl.get());
            if (rc == 1)
                break;
            int err = SSL_get_error(ssl.get(), rc);
            auto rem_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count());
            if (rem_ms <= 0)
                throw KeeperException::fromMessage(Error::ZOPERATIONTIMEOUT, "QuasarClient: Pure-PQ mTLS handshake timed out");
            if (err == SSL_ERROR_WANT_READ)
            {
                if (!waitFdReady(sock_fd, POLLIN, rem_ms))
                    throw KeeperException::fromMessage(Error::ZOPERATIONTIMEOUT, "QuasarClient: Pure-PQ mTLS handshake read timeout");
                continue;
            }
            if (err == SSL_ERROR_WANT_WRITE)
            {
                if (!waitFdReady(sock_fd, POLLOUT, rem_ms))
                    throw KeeperException::fromMessage(Error::ZOPERATIONTIMEOUT, "QuasarClient: Pure-PQ mTLS handshake write timeout");
                continue;
            }
            throw KeeperException(
                Error::ZAUTHFAILED,
                "QuasarClient: Pure-PQ mTLS handshake rejected by peer or local policy (SSL error {})",
                err);
        }

        auto verified_info = DB::verifyNegotiatedPurePQTLS(ssl.get(), tls_cfg, /*is_server=*/false);
        {
            std::lock_guard lock(state_mu);
            tls_info = std::move(verified_info);
        }
        active_ssl = ssl.get();
#else
        throw KeeperException::fromMessage(Error::ZUNIMPLEMENTED, "QuasarClient: Pure-PQ TLS requires USE_SSL=1");
#endif
    }

    /// Exchange lux.network/zap v1.2.14 NodeID handshake ([4B LE len][80B ZAP handshake]).
    const String cid = !args.quasar_zap.client_id.empty()
        ? args.quasar_zap.client_id
        : ("datastore-quasar-" + std::to_string(steadyNowUs()));
    auto hs_payload = encodeZAPNodeIDHandshake(cid);
    std::vector<uint8_t> hs_frame(4 + hs_payload.size());
    putLE32(hs_frame.data(), static_cast<uint32_t>(hs_payload.size()));
    std::memcpy(hs_frame.data() + 4, hs_payload.data(), hs_payload.size());

    if (!writeAllSync(sock_fd, active_ssl, hs_frame, timeout_ms))
        throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: failed to send ZAP NodeID handshake");

    std::array<uint8_t, 4> len_buf{};
    if (!readExactSync(sock_fd, active_ssl, len_buf, timeout_ms))
        throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: failed to read peer ZAP NodeID handshake header");

    uint32_t peer_hs_len = getLE32(len_buf.data());
    if (peer_hs_len < ZAP_HEADER_SIZE + 64 || peer_hs_len > 4096)
        throw KeeperException::fromMessage(Error::ZMARSHALLINGERROR, "QuasarClient: invalid peer ZAP NodeID handshake length");

    std::vector<uint8_t> peer_hs(peer_hs_len);
    if (!readExactSync(sock_fd, active_ssl, peer_hs, timeout_ms))
        throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: truncated peer ZAP NodeID handshake");

    auto peer_id = decodeZAPNodeIDHandshake(peer_hs);
    if (!peer_id)
        throw KeeperException::fromMessage(Error::ZMARSHALLINGERROR, "QuasarClient: malformed peer ZAP NodeID handshake");

    {
        std::lock_guard lock(state_mu);
        connected_node_idx = original_index;
        connected_host_port = host + ":" + port;
        connected_peer_id = std::move(*peer_id);
    }
    last_received_us.store(steadyNowUs(), std::memory_order_relaxed);
}

void QuasarClient::bootstrapSessionAndWatches()
{
    std::random_device rd;
    std::mt19937_64 gen(rd());
    int64_t sid = static_cast<int64_t>(gen() & 0x7FFFFFFFFFFFFFFFULL);
    if (sid == 0)
        sid = 1;

    std::array<uint8_t, PASSWORD_LENGTH> pass{};
    if (!args.password.empty())
    {
        const auto & pstr = args.password.value();
        std::memcpy(pass.data(), pstr.data(), std::min<size_t>(pstr.size(), PASSWORD_LENGTH));
    }
    else
    {
        for (size_t i = 0; i < PASSWORD_LENGTH; ++i)
            pass[i] = static_cast<uint8_t>(gen() & 0xFFu);
    }

    auto sess_mut = encodeQuasarSessionCreateMutation(sid, args.session_timeout_ms, pass);

    struct SessionWaitState
    {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        QuasarApplyResponse resp;
    };
    auto sess_state = std::make_shared<SessionWaitState>();

    submitRawBatch(
        {std::move(sess_mut)},
        [sess_state](const QuasarApplyResponse & resp)
        {
            {
                std::lock_guard lk(sess_state->mu);
                sess_state->resp = resp;
                sess_state->done = true;
            }
            sess_state->cv.notify_one();
        });

    {
        std::unique_lock lk(sess_state->mu);
        if (!sess_state->cv.wait_for(
                lk,
                std::chrono::milliseconds(std::max(100, args.connection_timeout_ms)),
                [&sess_state] { return sess_state->done; }))
            throw KeeperException::fromMessage(Error::ZOPERATIONTIMEOUT, "QuasarClient: session creation timed out");
        if (!sess_state->resp.ok)
            throw KeeperException(Error::ZCONNECTIONLOSS, "QuasarClient: session creation rejected by Quasar: {}", sess_state->resp.err);
    }

    session_id.store(sid, std::memory_order_release);

    if (args.quasar_zap.subscribe_watches)
    {
        struct WatchSubscribeWaitState
        {
            std::mutex mu;
            std::condition_variable cv;
            bool done = false;
            QuasarFinalizedAck ack;
        };
        auto watch_state = std::make_shared<WatchSubscribeWaitState>();

        const uint32_t corr_id = next_corr_id.fetch_add(1, std::memory_order_relaxed);
        {
            std::lock_guard lk(pending_mu);
            if (isExpired())
                throw KeeperException::fromMessage(Error::ZCONNECTIONLOSS, "QuasarClient: connection closed before watch subscribe");
            pending_calls[corr_id] = PendingCall{
                .op = ZAP_OP_CLIENT_WATCH_SUBSCRIBE,
                .on_ack = [watch_state](const QuasarFinalizedAck & ack)
                {
                    {
                        std::lock_guard wl(watch_state->mu);
                        watch_state->ack = ack;
                        watch_state->done = true;
                    }
                    watch_state->cv.notify_one();
                },
            };
        }

        const std::array<uint8_t, 1> sub_flag{1};
        auto zap_msg = encodeZAPRaw(ZAP_OP_CLIENT_WATCH_SUBSCRIBE, sub_flag);
        auto corr = wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_REQ, zap_msg);
        enqueueOutgoingFrame(std::move(corr));

        std::unique_lock wl(watch_state->mu);
        if (!watch_state->cv.wait_for(
                wl,
                std::chrono::milliseconds(std::max(100, args.connection_timeout_ms)),
                [&watch_state] { return watch_state->done; }))
            throw KeeperException::fromMessage(Error::ZOPERATIONTIMEOUT, "QuasarClient: watch subscribe timed out");
        if (!watch_state->ack.ok)
            throw KeeperException(Error::ZCONNECTIONLOSS, "QuasarClient: watch subscribe rejected: {}", watch_state->ack.err);
    }
}

void QuasarClient::closeTransportLocked()
{
#if USE_SSL
    if (ssl)
    {
        SSL_shutdown(ssl.get());
        ssl.reset();
    }
    ssl_ctx.reset();
#endif
    if (sock_fd >= 0)
    {
        ::shutdown(sock_fd, SHUT_RDWR);
        ::close(sock_fd);
        sock_fd = -1;
    }
}

void QuasarClient::wakeIOThread()
{
    if (wakeup_pipe[1] >= 0)
    {
        const uint8_t b = 1;
        [[maybe_unused]] ssize_t ignored = ::write(wakeup_pipe[1], &b, 1);
    }
}

void QuasarClient::enqueueOutgoingFrame(std::vector<uint8_t> frame)
{
    std::vector<uint8_t> framed(4 + frame.size());
    putLE32(framed.data(), static_cast<uint32_t>(frame.size()));
    std::memcpy(framed.data() + 4, frame.data(), frame.size());
    {
        std::lock_guard lock(send_mu);
        send_queue.push_back(std::move(framed));
    }
    wakeIOThread();
}

void QuasarClient::enqueueCallback(std::function<void()> fn)
{
    {
        std::lock_guard lock(cb_mu);
        if (cb_stop)
            return;
        cb_queue.push_back(std::move(fn));
    }
    cb_cv.notify_one();
}

void QuasarClient::callbackThreadLoop()
{
    DB::setThreadName("QuasarClientCB");
    while (true)
    {
        std::function<void()> fn;
        {
            std::unique_lock lock(cb_mu);
            cb_cv.wait(lock, [this] { return cb_stop || !cb_queue.empty(); });
            if (cb_queue.empty())
                break;
            fn = std::move(cb_queue.front());
            cb_queue.pop_front();
        }
        try
        {
            fn();
        }
        catch (...)
        {
            /// Per IKeeper contract: exception in callback expires the session.
            finalize("Exception thrown in QuasarClient callback");
        }
    }
}

void QuasarClient::ioThreadLoop()
{
    DB::setThreadName("QuasarClientIO");

    std::vector<uint8_t> read_buf;
    read_buf.reserve(64 * 1024);
    std::vector<uint8_t> write_buf;
    size_t write_off = 0;

    bool ssl_want_read_for_write = false;
    bool ssl_want_write_for_read = false;

    while (!stopping.load(std::memory_order_acquire) && !expired.load(std::memory_order_acquire))
    {
        /// Pull queued outgoing frames into write_buf (coalescing pipelined calls!).
        if (write_off == write_buf.size())
        {
            write_buf.clear();
            write_off = 0;
        }
        {
            std::lock_guard lock(send_mu);
            while (!send_queue.empty() && write_buf.size() < 4 * 1024 * 1024)
            {
                auto & front = send_queue.front();
                write_buf.insert(write_buf.end(), front.begin(), front.end());
                send_queue.pop_front();
            }
        }

        const bool have_pending_write = write_off < write_buf.size();
        bool has_ssl_buffered = false;
#if USE_SSL
        if (ssl && SSL_pending(ssl.get()) > 0)
            has_ssl_buffered = true;
#endif

        if (!has_ssl_buffered)
        {
            pollfd pfds[2]{};
            pfds[0].fd = sock_fd;
            pfds[0].events = POLLIN;
            if (have_pending_write || ssl_want_write_for_read)
                pfds[0].events |= POLLOUT;
            if (ssl_want_read_for_write)
                pfds[0].events |= POLLIN;

            pfds[1].fd = wakeup_pipe[0];
            pfds[1].events = POLLIN;

            int rc = ::poll(pfds, 2, 100);
            if (rc < 0)
            {
                if (errno == EINTR)
                    continue;
                break;
            }
            if (pfds[1].revents & POLLIN)
            {
                uint8_t drain[64];
                while (::read(wakeup_pipe[0], drain, sizeof(drain)) > 0) {}
            }
            if (pfds[0].revents & (POLLERR | POLLNVAL))
                break;
        }

        if (stopping.load(std::memory_order_acquire) || expired.load(std::memory_order_acquire))
            break;

        /// 1. Flush outgoing writes (non-blocking).
        ssl_want_read_for_write = false;
        while (write_off < write_buf.size())
        {
            size_t chunk = std::min<size_t>(write_buf.size() - write_off, 64 * 1024);
#if USE_SSL
            if (ssl)
            {
                int n = SSL_write(ssl.get(), write_buf.data() + write_off, static_cast<int>(chunk));
                if (n > 0)
                {
                    write_off += static_cast<size_t>(n);
                    continue;
                }
                int err = SSL_get_error(ssl.get(), n);
                if (err == SSL_ERROR_WANT_WRITE)
                    break;
                if (err == SSL_ERROR_WANT_READ)
                {
                    ssl_want_read_for_write = true;
                    break;
                }
                failAllPendingAndWatches("QuasarClient TLS write error");
                return;
            }
#endif
            int flags = 0;
#ifdef MSG_NOSIGNAL
            flags = MSG_NOSIGNAL;
#endif
            ssize_t n = ::send(sock_fd, write_buf.data() + write_off, chunk, flags);
            if (n > 0)
            {
                write_off += static_cast<size_t>(n);
                continue;
            }
            if (n < 0 && errno == EINTR)
                continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
                break;
            failAllPendingAndWatches("QuasarClient TCP write error");
            return;
        }

        /// 2. Read incoming bytes (non-blocking).
        ssl_want_write_for_read = false;
        uint8_t tmp[32 * 1024];
        while (true)
        {
#if USE_SSL
            if (ssl)
            {
                int n = SSL_read(ssl.get(), tmp, sizeof(tmp));
                if (n > 0)
                {
                    read_buf.insert(read_buf.end(), tmp, tmp + n);
                    last_received_us.store(steadyNowUs(), std::memory_order_relaxed);
                    continue;
                }
                int err = SSL_get_error(ssl.get(), n);
                if (err == SSL_ERROR_WANT_READ)
                    break;
                if (err == SSL_ERROR_WANT_WRITE)
                {
                    ssl_want_write_for_read = true;
                    break;
                }
                failAllPendingAndWatches("QuasarClient TLS connection closed");
                return;
            }
#endif
            ssize_t n = ::recv(sock_fd, tmp, sizeof(tmp), 0);
            if (n > 0)
            {
                read_buf.insert(read_buf.end(), tmp, tmp + n);
                last_received_us.store(steadyNowUs(), std::memory_order_relaxed);
                continue;
            }
            if (n == 0)
            {
                failAllPendingAndWatches("QuasarClient TCP peer closed connection");
                return;
            }
            if (errno == EINTR)
                continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK)
                break;
            failAllPendingAndWatches("QuasarClient TCP read error");
            return;
        }

        /// 3. Parse complete [4B LE len][frame] messages from read_buf.
        size_t consumed = 0;
        while (read_buf.size() - consumed >= 4)
        {
            uint32_t frame_len = getLE32(read_buf.data() + consumed);
            if (frame_len == 0 || frame_len > ZAP_MAX_FRAME_SIZE)
            {
                failAllPendingAndWatches("QuasarClient protocol framing error: invalid frame length");
                return;
            }
            if (read_buf.size() - consumed < 4u + frame_len)
                break;
            std::span<const uint8_t> frame(read_buf.data() + consumed + 4, frame_len);
            handleIncomingFrame(frame);
            consumed += 4u + frame_len;
        }
        if (consumed > 0)
        {
            if (consumed == read_buf.size())
                read_buf.clear();
            else
                read_buf.erase(read_buf.begin(), read_buf.begin() + static_cast<ptrdiff_t>(consumed));
        }
    }

    if (!expired.load(std::memory_order_acquire))
        failAllPendingAndWatches("QuasarClient I/O loop terminated");
}

bool QuasarClient::verifyAndTrackState(
    uint64_t epoch,
    uint64_t height,
    const Hash32 & state_hash,
    const std::optional<QuasarCert> & cert,
    String & err_out)
{
    if (args.quasar_zap.verify_state_hash)
    {
        if (height > 0 && isAllZeroHash(state_hash))
        {
            err_out = "Quasar response carries zero StateHash at height > 0";
            return false;
        }
        std::lock_guard lock(state_mu);
        const uint64_t prev_ep = last_epoch.load(std::memory_order_relaxed);
        const uint64_t prev_h = last_height.load(std::memory_order_relaxed);
        if (epoch < prev_ep)
        {
            err_out = "Quasar epoch regression detected";
            return false;
        }
        if (epoch == prev_ep && height < prev_h)
        {
            err_out = "Quasar height regression detected within epoch";
            return false;
        }
        if (epoch == prev_ep && height == prev_h && has_state_hash && state_hash != last_state_hash)
        {
            err_out = "Quasar StateHash equivocation detected at identical (epoch, height)";
            return false;
        }
    }

    if (args.quasar_zap.verify_cert && cert.has_value())
    {
        if (!verifyQuasarCert(
                *cert,
                epoch,
                height,
                args.quasar_zap.quorum_threshold,
                args.quasar_zap.validator_mldsa_pubkeys,
                err_out))
            return false;
    }
    else if (args.quasar_zap.verify_cert && args.quasar_zap.include_cert && !cert.has_value() && height > 0)
    {
        /// Cert is optional on ReadLinearizable and WatchEvent, mandatory only when passed in ApplyReply.
    }

    {
        std::lock_guard lock(state_mu);
        if (epoch > last_epoch.load(std::memory_order_relaxed)
            || (epoch == last_epoch.load(std::memory_order_relaxed) && height >= last_height.load(std::memory_order_relaxed)))
        {
            last_epoch.store(epoch, std::memory_order_release);
            last_height.store(height, std::memory_order_release);
            last_state_hash = state_hash;
            has_state_hash = true;
            if (cert)
                last_verified_cert = *cert;
        }
    }
    return true;
}

void QuasarClient::handleIncomingFrame(std::span<const uint8_t> frame)
{
    uint32_t corr_id = 0;
    uint32_t flag = 0;
    std::span<const uint8_t> inner_zap;

    if (unwrapZAPCorrelated(frame, corr_id, flag, inner_zap))
    {
        if (flag != ZAP_REQ_FLAG_RESP)
            return;

        uint16_t op = 0;
        std::vector<uint8_t> payload;
        if (!decodeZAPRaw(inner_zap, op, payload))
            return;

        PendingCall call;
        bool found = false;
        {
            std::lock_guard lock(pending_mu);
            auto it = pending_calls.find(corr_id);
            if (it != pending_calls.end())
            {
                call = std::move(it->second);
                pending_calls.erase(it);
                found = true;
            }
        }
        if (!found)
            return;

        if (call.op == ZAP_OP_CLIENT_APPLY_BATCH)
        {
            auto ack = decodeQuasarFinalizedAck(payload);
            if (!ack || !ack->ok)
            {
                PendingApply apply;
                bool has_apply = false;
                {
                    std::lock_guard lock(pending_mu);
                    auto ait = pending_applies.find(call.apply_req_id);
                    if (ait != pending_applies.end())
                    {
                        apply = std::move(ait->second);
                        pending_applies.erase(ait);
                        has_apply = true;
                    }
                }
                if (has_apply && apply.on_reply)
                {
                    QuasarApplyResponse fail_resp;
                    fail_resp.req_id = call.apply_req_id;
                    fail_resp.ok = false;
                    fail_resp.err = ack ? ack->err : "malformed ApplyBatch ack";
                    enqueueCallback([cb = std::move(apply.on_reply), r = std::move(fail_resp)]() { cb(r); });
                }
            }
            return;
        }

        if (call.op == ZAP_OP_CLIENT_READ_LINEARIZABLE)
        {
            auto rresp = decodeQuasarReadResp(payload);
            if (!rresp)
            {
                if (call.on_read_done)
                    enqueueCallback([cb = std::move(call.on_read_done)]() { cb(Error::ZMARSHALLINGERROR, {}); });
                return;
            }
            if (!rresp->ok)
            {
                if (call.on_read_done)
                    enqueueCallback([cb = std::move(call.on_read_done)]() { cb(Error::ZSYSTEMERROR, {}); });
                return;
            }
            String verr;
            if (!verifyAndTrackState(rresp->epoch, rresp->height, rresp->state_hash, std::nullopt, verr))
            {
                if (call.on_read_done)
                    enqueueCallback([cb = std::move(call.on_read_done)]() { cb(Error::ZDATAINCONSISTENCY, {}); });
                return;
            }
            if (call.on_read_done)
                enqueueCallback([cb = std::move(call.on_read_done), data = std::move(rresp->data)]() mutable { cb(Error::ZOK, std::move(data)); });
            return;
        }

        if (call.op == ZAP_OP_CLIENT_WATCH_SUBSCRIBE)
        {
            auto ack = decodeQuasarFinalizedAck(payload);
            QuasarFinalizedAck resolved = ack.value_or(QuasarFinalizedAck{.ok = false, .height = 0, .err = "malformed watch ack"});
            if (call.on_ack)
                enqueueCallback([cb = std::move(call.on_ack), resolved]() { cb(resolved); });
            return;
        }
        return;
    }

    /// Uncorrelated server -> client push (0x3D ApplyReply or 0x3C WatchEvent).
    uint16_t op = 0;
    std::vector<uint8_t> payload;
    if (!decodeZAPRaw(frame, op, payload))
        return;

    if (op == ZAP_OP_CLIENT_APPLY_REPLY)
    {
        auto resp = decodeQuasarApplyResp(payload);
        if (!resp)
            return;

        if (resp->ok)
        {
            if (args.quasar_zap.verify_cert && args.quasar_zap.include_cert && !resp->cert.has_value())
            {
                resp->ok = false;
                resp->err = "QuasarCert missing from ApplyReply while verify_cert is enabled";
            }
            else
            {
                String verr;
                if (!verifyAndTrackState(resp->epoch, resp->height, resp->state_hash, resp->cert, verr))
                {
                    resp->ok = false;
                    resp->err = "Quasar cryptographic verification failed: " + verr;
                }
            }
        }

        PendingApply apply;
        bool found = false;
        {
            std::lock_guard lock(pending_mu);
            auto it = pending_applies.find(resp->req_id);
            if (it != pending_applies.end())
            {
                apply = std::move(it->second);
                pending_applies.erase(it);
                found = true;
            }
        }
        if (found && apply.on_reply)
            enqueueCallback([cb = std::move(apply.on_reply), r = std::move(*resp)]() { cb(r); });
        return;
    }

    if (op == ZAP_OP_CLIENT_WATCH_EVENT)
    {
        auto ev = decodeQuasarWatchEvent(payload);
        if (!ev)
            return;
        String verr;
        if (!verifyAndTrackState(ev->epoch, ev->height, ev->state_hash, std::nullopt, verr))
            return;
        handleWatchPush(*ev);
    }
}

void QuasarClient::handleWatchPush(const QuasarWatchEvent & ev)
{
    auto triggers = extractWatchTriggersFromMutationPayload(ev.payload);
    if (triggers.empty())
        return;

    std::vector<std::pair<WatchCallbackPtrOrEventPtr, WatchResponse>> to_fire;
    {
        std::lock_guard lock(watch_registry_mu);
        for (const auto & [full_path, event_type] : triggers)
        {
            auto dit = data_watches.find(full_path);
            if (dit != data_watches.end())
            {
                WatchResponse wr;
                wr.type = static_cast<int32_t>(event_type);
                wr.state = State::CONNECTED;
                wr.path = stripChroot(full_path);
                wr.zxid = static_cast<int64_t>(ev.height);
                for (const auto & w : dit->second)
                    to_fire.emplace_back(w, wr);
                data_watches.erase(dit);
            }

            if (event_type == Event::CREATED || event_type == Event::DELETED)
            {
                const String parent = parentPathOf(full_path);
                auto lit = list_watches.find(parent);
                if (lit != list_watches.end())
                {
                    WatchResponse wr;
                    wr.type = static_cast<int32_t>(Event::CHILD);
                    wr.state = State::CONNECTED;
                    wr.path = stripChroot(parent);
                    wr.zxid = static_cast<int64_t>(ev.height);
                    for (const auto & w : lit->second)
                        to_fire.emplace_back(w, wr);
                    list_watches.erase(lit);
                }
            }
        }
    }

    if (!to_fire.empty())
    {
        enqueueCallback([items = std::move(to_fire)]()
        {
            for (const auto & [watch, resp] : items)
                watch.invoke(resp);
        });
    }
}

void QuasarClient::registerWatch(const String & full_path, WatchCallbackPtrOrEventPtr watch, bool is_list_watch)
{
    if (!watch)
        return;
    std::lock_guard lock(watch_registry_mu);
    if (is_list_watch)
        list_watches[full_path].insert(std::move(watch));
    else
        data_watches[full_path].insert(std::move(watch));
}

String QuasarClient::applyChroot(const String & path) const
{
    if (args.chroot.empty())
        return path.empty() ? "/" : path;
    if (path.empty() || path == "/")
        return args.chroot;
    if (path.front() == '/')
        return args.chroot + path;
    return args.chroot + "/" + path;
}

String QuasarClient::stripChroot(const String & path) const
{
    if (args.chroot.empty() || !path.starts_with(args.chroot))
        return path;
    String stripped = path.substr(args.chroot.size());
    return stripped.empty() ? "/" : stripped;
}

void QuasarClient::submitRawBatch(
    std::vector<std::vector<uint8_t>> payloads,
    std::function<void(const QuasarApplyResponse &)> callback)
{
    if (isExpired())
    {
        QuasarApplyResponse r;
        r.ok = false;
        r.err = "session expired";
        if (callback)
            callback(r);
        return;
    }

    const uint64_t req_id = next_apply_req_id.fetch_add(1, std::memory_order_relaxed);
    const uint32_t corr_id = next_corr_id.fetch_add(1, std::memory_order_relaxed);

    bool already_expired = false;
    {
        std::lock_guard lock(pending_mu);
        if (isExpired())
        {
            already_expired = true;
        }
        else
        {
            pending_applies[req_id] = PendingApply{.on_reply = std::move(callback)};
            pending_calls[corr_id] = PendingCall{
                .op = ZAP_OP_CLIENT_APPLY_BATCH,
                .apply_req_id = req_id,
            };
        }
    }
    if (already_expired)
    {
        QuasarApplyResponse r;
        r.ok = false;
        r.err = "session expired";
        if (callback)
            callback(r);
        return;
    }

    auto req_bytes = encodeQuasarApplyReq(req_id, args.quasar_zap.include_cert, payloads);
    auto zap_msg = encodeZAPRaw(ZAP_OP_CLIENT_APPLY_BATCH, req_bytes);
    auto corr = wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_REQ, zap_msg);
    enqueueOutgoingFrame(std::move(corr));
}

void QuasarClient::sendWriteRequest(QuasarKeeperReq req, std::function<void(Error, const QuasarKeeperResp &)> cb)
{
    if (isExpired())
    {
        if (cb)
            cb(Error::ZSESSIONEXPIRED, {});
        return;
    }

    req.xid = next_xid.fetch_add(1, std::memory_order_relaxed);
    auto mut_bytes = encodeQuasarRequestMutation(session_id.load(std::memory_order_acquire), req);

    submitRawBatch(
        {std::move(mut_bytes)},
        [this, cb = std::move(cb)](const QuasarApplyResponse & aresp)
        {
            if (!aresp.ok)
            {
                Error code = aresp.err.find("verification") != String::npos
                    ? Error::ZDATAINCONSISTENCY
                    : Error::ZCONNECTIONLOSS;
                if (cb)
                    cb(code, {});
                return;
            }
            if (aresp.results.empty())
            {
                if (cb)
                    cb(Error::ZMARSHALLINGERROR, {});
                return;
            }
            if (!aresp.results[0].err.empty())
            {
                if (cb)
                    cb(Error::ZSYSTEMERROR, {});
                return;
            }
            auto decoded = decodeQuasarKeeperResponse(aresp.results[0].data);
            if (!decoded)
            {
                if (cb)
                    cb(Error::ZMARSHALLINGERROR, {});
                return;
            }
            if (decoded->zxid > 0)
                last_zxid_seen.store(decoded->zxid, std::memory_order_release);
            if (cb)
                cb(decoded->err, *decoded);
        });
}

void QuasarClient::sendReadRequest(
    QuasarKeeperReq req,
    std::function<void(Error, const QuasarKeeperResp &)> cb,
    WatchCallbackPtrOrEventPtr watch,
    bool is_list_watch)
{
    if (isExpired())
    {
        if (cb)
            cb(Error::ZSESSIONEXPIRED, {});
        return;
    }

    req.xid = next_xid.fetch_add(1, std::memory_order_relaxed);
    req.watch = static_cast<bool>(watch);
    const String watch_path = req.path;

    auto query_bytes = encodeQuasarReadQuery(req);
    const uint32_t corr_id = next_corr_id.fetch_add(1, std::memory_order_relaxed);

    bool already_expired = false;
    {
        std::lock_guard lock(pending_mu);
        if (isExpired())
        {
            already_expired = true;
        }
        else
        {
            pending_calls[corr_id] = PendingCall{
                .op = ZAP_OP_CLIENT_READ_LINEARIZABLE,
                .on_read_done = [this, cb = std::move(cb), watch = std::move(watch), watch_path, is_list_watch, op = req.op](
                                    Error transport_err,
                                    std::vector<uint8_t> data) mutable
                {
                    if (transport_err != Error::ZOK)
                    {
                        if (cb)
                            cb(transport_err, {});
                        return;
                    }
                    auto decoded = decodeQuasarKeeperResponse(data);
                    if (!decoded)
                    {
                        if (cb)
                            cb(Error::ZMARSHALLINGERROR, {});
                        return;
                    }
                    if (decoded->zxid > 0)
                        last_zxid_seen.store(decoded->zxid, std::memory_order_release);

                    /// Register watch per ZooKeeper semantics (exists registers even on ZNONODE; get/list register on ZOK).
                    if (watch && (decoded->err == Error::ZOK || (op == OpNum::Exists && decoded->err == Error::ZNONODE)))
                        registerWatch(watch_path, std::move(watch), is_list_watch);

                    if (cb)
                        cb(decoded->err, *decoded);
                },
            };
        }
    }
    if (already_expired)
    {
        if (cb)
            cb(Error::ZSESSIONEXPIRED, {});
        return;
    }

    auto zap_msg = encodeZAPRaw(ZAP_OP_CLIENT_READ_LINEARIZABLE, query_bytes);
    auto corr = wrapZAPCorrelated(corr_id, ZAP_REQ_FLAG_REQ, zap_msg);
    enqueueOutgoingFrame(std::move(corr));
}

void QuasarClient::failAllPendingAndWatches(const String & reason)
{
    if (expired.exchange(true, std::memory_order_acq_rel))
        return;
    stopping.store(true, std::memory_order_release);

#if USE_SILK
    expired_event.set();
#endif

    std::unordered_map<uint32_t, PendingCall> calls_to_fail;
    std::unordered_map<uint64_t, PendingApply> applies_to_fail;
    {
        std::lock_guard lock(pending_mu);
        calls_to_fail.swap(pending_calls);
        applies_to_fail.swap(pending_applies);
    }

    Watches d_watches;
    Watches l_watches;
    {
        std::lock_guard lock(watch_registry_mu);
        d_watches.swap(data_watches);
        l_watches.swap(list_watches);
    }

    enqueueCallback([calls = std::move(calls_to_fail), applies = std::move(applies_to_fail), d = std::move(d_watches), l = std::move(l_watches), reason]() mutable
    {
        for (auto & [_, call] : calls)
        {
            if (call.on_read_done)
                call.on_read_done(Error::ZSESSIONEXPIRED, {});
            if (call.on_ack)
                call.on_ack(QuasarFinalizedAck{.ok = false, .height = 0, .err = reason});
        }
        for (auto & [req_id, apply] : applies)
        {
            if (apply.on_reply)
            {
                QuasarApplyResponse r;
                r.req_id = req_id;
                r.ok = false;
                r.err = reason;
                apply.on_reply(r);
            }
        }
        WatchResponse wr;
        wr.type = Event::SESSION;
        wr.state = State::EXPIRED_SESSION;
        wr.error = Error::ZSESSIONEXPIRED;
        for (auto & [_, set] : d)
            for (const auto & w : set)
                w.invoke(wr);
        for (auto & [_, set] : l)
            for (const auto & w : set)
                w.invoke(wr);
    });
}

void QuasarClient::finalize(const String & reason)
{
    failAllPendingAndWatches(reason);
    wakeIOThread();
    {
        std::lock_guard lock(cb_mu);
        cb_stop = true;
    }
    cb_cv.notify_all();
}

// --- IKeeper method implementations (100% ZK-wire-free!) ---

void QuasarClient::create(
    const String & path,
    const String & data,
    bool is_ephemeral,
    bool is_sequential,
    const ACLs & acls,
    CreateCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::Create;
    req.path = applyChroot(path);
    req.data = data;
    req.flags = (is_ephemeral ? 1 : 0) | (is_sequential ? 2 : 0);
    req.acls = acls;

    sendWriteRequest(std::move(req), [this, cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        CreateResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.path_created = stripChroot(kr.path_created);
        cb(resp);
    });
}

void QuasarClient::remove(const String & path, int32_t version, RemoveCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::Remove;
    req.path = applyChroot(path);
    req.version = version;

    sendWriteRequest(std::move(req), [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        RemoveResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        cb(resp);
    });
}

void QuasarClient::removeRecursive(const String & path, uint32_t remove_nodes_limit, RemoveRecursiveCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::RemoveRecursive;
    req.path = applyChroot(path);
    req.remove_limit = remove_nodes_limit;

    sendWriteRequest(std::move(req), [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        RemoveRecursiveResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        cb(resp);
    });
}

void QuasarClient::listRecursive(const String & path, uint32_t get_children_recursive_nodes_limit, ListRecursiveCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::ListRecursive;
    req.path = applyChroot(path);
    req.remove_limit = get_children_recursive_nodes_limit;

    sendReadRequest(std::move(req), [this, cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        ListRecursiveResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.children.reserve(kr.children.size());
        for (const auto & c : kr.children)
            resp.children.push_back(stripChroot(c));
        cb(resp);
    });
}

void QuasarClient::listWithOptions(
    const String & path,
    const ListOptions & options,
    ListWithOptionsCallback callback,
    WatchCallbackPtrOrEventPtr watch)
{
    QuasarKeeperReq req;
    req.op = OpNum::FilteredListWithStatsAndData;
    req.path = applyChroot(path);
    req.list_filter = static_cast<uint8_t>(options.filter);
    req.with_stat = options.with_stat;
    req.with_data = options.with_data;

    sendReadRequest(
        std::move(req),
        [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
        {
            if (!cb)
                return;
            ListWithOptionsResponse resp;
            resp.error = err;
            resp.zxid = kr.zxid;
            resp.names = kr.children;
            resp.stat = kr.stat;
            resp.stats = kr.child_stats;
            resp.data = kr.child_data;
            cb(resp);
        },
        std::move(watch),
        /*is_list_watch=*/true);
}

void QuasarClient::exists(const String & path, ExistsCallback callback, WatchCallbackPtrOrEventPtr watch)
{
    QuasarKeeperReq req;
    req.op = OpNum::Exists;
    req.path = applyChroot(path);

    sendReadRequest(
        std::move(req),
        [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
        {
            if (!cb)
                return;
            ExistsResponse resp;
            resp.error = err;
            resp.zxid = kr.zxid;
            resp.stat = kr.stat;
            cb(resp);
        },
        std::move(watch),
        /*is_list_watch=*/false);
}

void QuasarClient::get(const String & path, GetCallback callback, WatchCallbackPtrOrEventPtr watch)
{
    QuasarKeeperReq req;
    req.op = OpNum::Get;
    req.path = applyChroot(path);

    sendReadRequest(
        std::move(req),
        [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
        {
            if (!cb)
                return;
            GetResponse resp;
            resp.error = err;
            resp.zxid = kr.zxid;
            resp.data = kr.data;
            resp.stat = kr.stat;
            cb(resp);
        },
        std::move(watch),
        /*is_list_watch=*/false);
}

void QuasarClient::set(const String & path, const String & data, int32_t version, SetCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::Set;
    req.path = applyChroot(path);
    req.data = data;
    req.version = version;

    sendWriteRequest(std::move(req), [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        SetResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.stat = kr.stat;
        cb(resp);
    });
}

void QuasarClient::list(
    const String & path,
    ListRequestType list_request_type,
    ListCallback callback,
    WatchCallbackPtrOrEventPtr watch,
    bool with_stat,
    bool with_data)
{
    QuasarKeeperReq req;
    if (with_stat || with_data)
        req.op = OpNum::FilteredListWithStatsAndData;
    else if (list_request_type != ListRequestType::ALL)
        req.op = OpNum::FilteredList;
    else
        req.op = OpNum::List;
    req.path = applyChroot(path);
    req.list_filter = static_cast<uint8_t>(list_request_type);
    req.with_stat = with_stat;
    req.with_data = with_data;

    sendReadRequest(
        std::move(req),
        [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
        {
            if (!cb)
                return;
            ListResponse resp;
            resp.error = err;
            resp.zxid = kr.zxid;
            resp.names = kr.children;
            resp.stat = kr.stat;
            resp.stats = kr.child_stats;
            resp.data = kr.child_data;
            cb(resp);
        },
        std::move(watch),
        /*is_list_watch=*/true);
}

void QuasarClient::check(const String & path, int32_t version, CheckCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::Check;
    req.path = applyChroot(path);
    req.version = version;

    sendReadRequest(std::move(req), [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        CheckResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        cb(resp);
    });
}

void QuasarClient::sync(const String & path, SyncCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::Sync;
    req.path = applyChroot(path);

    sendReadRequest(std::move(req), [this, cb = std::move(callback), path](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        SyncResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.path = kr.sync_path.empty() ? path : stripChroot(kr.sync_path);
        cb(resp);
    });
}

void QuasarClient::reconfig(
    std::string_view /*joining*/,
    std::string_view /*leaving*/,
    std::string_view /*new_members*/,
    int32_t /*version*/,
    ReconfigCallback callback)
{
    if (callback)
    {
        ReconfigResponse resp;
        resp.error = Error::ZUNIMPLEMENTED;
        enqueueCallback([cb = std::move(callback), resp]() { cb(resp); });
    }
}

void QuasarClient::getACL(const String & path, GetACLCallback callback)
{
    QuasarKeeperReq req;
    req.op = OpNum::GetACL;
    req.path = applyChroot(path);

    sendReadRequest(std::move(req), [cb = std::move(callback)](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        GetACLResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.acl = kr.acls;
        resp.stat = kr.stat;
        cb(resp);
    });
}

void QuasarClient::multi(const Requests & requests, MultiCallback callback)
{
    multi(std::span<const RequestPtr>(requests.data(), requests.size()), std::move(callback));
}

void QuasarClient::multi(std::span<const RequestPtr> requests, MultiCallback callback)
{
    if (requests.empty())
    {
        if (callback)
        {
            MultiResponse empty_resp;
            empty_resp.error = Error::ZOK;
            enqueueCallback([cb = std::move(callback), empty_resp]() { cb(empty_resp); });
        }
        return;
    }

    const size_t expected_size = requests.size();

    QuasarKeeperReq multi_req;
    multi_req.sub_requests.reserve(expected_size);
    bool all_reads = true;

    for (const auto & rptr : requests)
    {
        if (!rptr)
        {
            if (callback)
            {
                MultiResponse bad;
                bad.error = Error::ZBADARGUMENTS;
                padMultiErrorResponses(bad, expected_size, Error::ZBADARGUMENTS);
                enqueueCallback([cb = std::move(callback), resp = std::move(bad)]() { cb(resp); });
            }
            return;
        }

        QuasarKeeperReq sub;
        if (const auto * cr = dynamic_cast<const CreateRequest *>(rptr.get()))
        {
            sub.op = cr->not_exists ? OpNum::CreateIfNotExists : (cr->include_stats ? OpNum::Create2 : OpNum::Create);
            sub.path = applyChroot(cr->path);
            sub.data = cr->data;
            sub.flags = (cr->is_ephemeral ? 1 : 0) | (cr->is_sequential ? 2 : 0);
            sub.acls = cr->acls;
        }
        else if (const auto * rr = dynamic_cast<const RemoveRequest *>(rptr.get()))
        {
            sub.op = rr->try_remove ? OpNum::TryRemove : OpNum::Remove;
            sub.path = applyChroot(rr->path);
            sub.version = rr->version;
        }
        else if (const auto * rrr = dynamic_cast<const RemoveRecursiveRequest *>(rptr.get()))
        {
            sub.op = OpNum::RemoveRecursive;
            sub.path = applyChroot(rrr->path);
            sub.remove_limit = rrr->remove_nodes_limit;
        }
        else if (const auto * sr = dynamic_cast<const SetRequest *>(rptr.get()))
        {
            sub.op = OpNum::Set;
            sub.path = applyChroot(sr->path);
            sub.data = sr->data;
            sub.version = sr->version;
        }
        else if (const auto * chk = dynamic_cast<const CheckRequest *>(rptr.get()))
        {
            if (chk->not_exists)
                sub.op = OpNum::CheckNotExists;
            else if (chk->stat_to_check)
            {
                sub.op = OpNum::CheckStat;
                sub.stat_to_check = chk->stat_to_check;
            }
            else
                sub.op = OpNum::Check;
            sub.path = applyChroot(chk->path);
            sub.version = chk->version;
        }
        else if (const auto * gr = dynamic_cast<const GetRequest *>(rptr.get()))
        {
            sub.op = OpNum::Get;
            sub.path = applyChroot(gr->path);
        }
        else if (const auto * er = dynamic_cast<const ExistsRequest *>(rptr.get()))
        {
            sub.op = OpNum::Exists;
            sub.path = applyChroot(er->path);
        }
        else if (const auto * lr = dynamic_cast<const ListRequest *>(rptr.get()))
        {
            const bool ws = lr->with_stat.value_or(false);
            const bool wd = lr->with_data.value_or(false);
            sub.op = (ws || wd)
                ? OpNum::FilteredListWithStatsAndData
                : (lr->list_request_type.has_value() ? OpNum::FilteredList : OpNum::List);
            sub.path = applyChroot(lr->path);
            sub.list_filter = static_cast<uint8_t>(lr->list_request_type.value_or(ListRequestType::ALL));
            sub.with_stat = ws;
            sub.with_data = wd;
        }
        else if (const auto * gar = dynamic_cast<const GetACLRequest *>(rptr.get()))
        {
            sub.op = OpNum::GetACL;
            sub.path = applyChroot(gar->path);
        }
        else if (const auto * sar = dynamic_cast<const SetACLRequest *>(rptr.get()))
        {
            sub.op = OpNum::SetACL;
            sub.path = applyChroot(sar->path);
            sub.acls = sar->acls;
            sub.version = sar->version;
        }
        else
        {
            if (callback)
            {
                MultiResponse bad;
                bad.error = Error::ZUNIMPLEMENTED;
                padMultiErrorResponses(bad, expected_size, Error::ZUNIMPLEMENTED);
                enqueueCallback([cb = std::move(callback), resp = std::move(bad)]() { cb(resp); });
            }
            return;
        }

        if (!isReadOnlyOp(sub.op))
            all_reads = false;
        multi_req.sub_requests.push_back(std::move(sub));
    }

    multi_req.op = all_reads ? OpNum::MultiRead : OpNum::Multi;

    auto finish_cb = [this, cb = std::move(callback), expected_size](Error err, const QuasarKeeperResp & kr)
    {
        if (!cb)
            return;
        MultiResponse resp;
        resp.error = err;
        resp.zxid = kr.zxid;
        resp.responses.reserve(std::max(kr.sub_resps.size(), expected_size));
        for (const auto & sr : kr.sub_resps)
            resp.responses.push_back(makeTypedSubResponse(sr, args.chroot));
        padMultiErrorResponses(resp, expected_size, resp.error, kr.zxid);
        cb(resp);
    };

    if (all_reads)
        sendReadRequest(std::move(multi_req), std::move(finish_cb));
    else
        sendWriteRequest(std::move(multi_req), std::move(finish_cb));
}

}
