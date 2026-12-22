#pragma once

#include "config.h"

#if USE_ZAP && USE_SSL

#include <Common/Crypto/PurePQTLS.h>
#include <kj/async-io.h>
#include <kj/debug.h>
#include <kj/memory.h>
#include <kj/vector.h>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include <cstring>
#include <memory>
#include <string>

namespace DB
{

/// Async OpenSSL 3.5+ Pure-PQ mTLS 1.3 stream adapter over kj::AsyncIoStream.
/// Uses OpenSSL memory BIOs so the KJ event loop never blocks on TLS I/O, while
/// enforcing fail-closed TLS 1.3 + ML-KEM-1024/X25519MLKEM768 + FIPS 204 ML-DSA-65.
class PurePQTlsAsyncIoStream final : public kj::AsyncIoStream
{
public:
    PurePQTlsAsyncIoStream(
        kj::Own<kj::AsyncIoStream> inner_,
        SSL_CTX * ctx,
        const PurePQTLSConfig & tls_cfg_,
        bool is_server_)
        : inner(kj::mv(inner_))
        , tls_cfg(tls_cfg_)
        , is_server(is_server_)
        , ssl(SSL_new(ctx))
    {
        KJ_REQUIRE(ssl != nullptr, "PurePQTlsAsyncIoStream: SSL_new failed");
        rbio = BIO_new(BIO_s_mem());
        wbio = BIO_new(BIO_s_mem());
        KJ_REQUIRE(rbio != nullptr && wbio != nullptr, "PurePQTlsAsyncIoStream: BIO_new failed");
        BIO_set_mem_eof_return(rbio, -1);
        BIO_set_mem_eof_return(wbio, -1);
        SSL_set_bio(ssl.get(), rbio, wbio);

        if (is_server)
        {
            SSL_set_accept_state(ssl.get());
        }
        else
        {
            SSL_set_connect_state(ssl.get());
            if (!tls_cfg.server_name.empty())
                SSL_set_tlsext_host_name(ssl.get(), tls_cfg.server_name.c_str());
        }
    }

    ~PurePQTlsAsyncIoStream() = default;

    /// Performs the full async Pure-PQ mTLS 1.3 handshake and fail-closed post-handshake
    /// verification. Rejects plaintext, TLS < 1.3, P-256/classical groups, and non-ML-DSA certs.
    kj::Promise<PurePQHandshakeInfo> handshake()
    {
        return handshakeStep().then([this]() -> PurePQHandshakeInfo
        {
            try
            {
                handshake_info = verifyNegotiatedPurePQTLS(ssl.get(), tls_cfg, is_server);
            }
            catch (const std::exception & e)
            {
                KJ_FAIL_REQUIRE("Pure-PQ mTLS verification failed", e.what());
            }
            return handshake_info;
        });
    }

    const PurePQHandshakeInfo & getHandshakeInfo() const { return handshake_info; }

    kj::Promise<size_t> tryRead(void * buffer, size_t minBytes, size_t maxBytes) override
    {
        return tryReadLoop(static_cast<kj::byte *>(buffer), 0, minBytes, maxBytes);
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::byte> buffer) override
    {
        if (buffer.size() == 0)
            return kj::READY_NOW;
        return writeBytes(buffer, 0);
    }

    kj::Promise<void> write(kj::ArrayPtr<const kj::ArrayPtr<const kj::byte>> pieces) override
    {
        size_t total = 0;
        for (const auto & p : pieces)
            total += p.size();
        if (total == 0)
            return kj::READY_NOW;

        auto flat = kj::heapArray<kj::byte>(total);
        size_t off = 0;
        for (const auto & p : pieces)
        {
            if (p.size() > 0)
            {
                std::memcpy(flat.begin() + off, p.begin(), p.size());
                off += p.size();
            }
        }
        auto ptr = flat.asPtr();
        return writeBytes(ptr, 0).attach(kj::mv(flat));
    }

    kj::Promise<void> whenWriteDisconnected() override
    {
        return inner->whenWriteDisconnected();
    }

    void shutdownWrite() override
    {
        if (ssl && !write_shutdown)
        {
            write_shutdown = true;
            SSL_shutdown(ssl.get());
            /// Drain any final close_notify alert best-effort; underlying half-close follows.
            inner->shutdownWrite();
        }
    }

    void getsockopt(int level, int option, void * value, uint * length) override
    {
        inner->getsockopt(level, option, value, length);
    }

    void setsockopt(int level, int option, const void * value, uint length) override
    {
        inner->setsockopt(level, option, value, length);
    }

    void getsockname(struct sockaddr * addr, uint * length) override
    {
        inner->getsockname(addr, length);
    }

    void getpeername(struct sockaddr * addr, uint * length) override
    {
        inner->getpeername(addr, length);
    }

    kj::Maybe<int> getFd() const override { return inner->getFd(); }

private:
    static std::string sslErrors()
    {
        std::string out;
        unsigned long err = 0;
        while ((err = ERR_get_error()) != 0)
        {
            char buf[256];
            ERR_error_string_n(err, buf, sizeof(buf));
            if (!out.empty())
                out += "; ";
            out += buf;
        }
        return out.empty() ? "TLS error" : out;
    }

    kj::Promise<void> flushWriteBio()
    {
        const int pending = BIO_pending(wbio);
        if (pending <= 0)
            return kj::READY_NOW;

        auto out = kj::heapArray<kj::byte>(static_cast<size_t>(pending));
        int n = BIO_read(wbio, out.begin(), pending);
        if (n <= 0)
            return kj::READY_NOW;

        auto slice = out.slice(0, static_cast<size_t>(n));
        if (write_chain_active)
        {
            auto prev = kj::mv(write_chain);
            auto next = prev.then([this, slice]() { return inner->write(slice); }).attach(kj::mv(out));
            auto forked = next.fork();
            write_chain = forked.addBranch();
            return forked.addBranch();
        }
        else
        {
            write_chain_active = true;
            auto next = inner->write(slice).attach(kj::mv(out));
            auto forked = next.fork();
            write_chain = forked.addBranch();
            return forked.addBranch();
        }
    }

    kj::Promise<bool> fillReadBio()
    {
        return inner->tryRead(rx_scratch, 1, sizeof(rx_scratch)).then([this](size_t n) -> bool
        {
            if (n == 0)
                return false;
            int written = BIO_write(rbio, rx_scratch, static_cast<int>(n));
            KJ_REQUIRE(written == static_cast<int>(n), "PurePQTlsAsyncIoStream: BIO_write short write");
            return true;
        });
    }

    kj::Promise<void> handshakeStep()
    {
        ERR_clear_error();
        int rc = is_server ? SSL_accept(ssl.get()) : SSL_connect(ssl.get());
        auto flush_p = flushWriteBio();
        if (rc == 1)
            return flush_p;

        int err = SSL_get_error(ssl.get(), rc);
        if (err == SSL_ERROR_WANT_READ)
        {
            return flush_p.then([this]() { return fillReadBio(); }).then([this](bool got_data) -> kj::Promise<void>
            {
                if (!got_data)
                    KJ_FAIL_REQUIRE("PurePQTlsAsyncIoStream: peer disconnected during Pure-PQ mTLS handshake");
                return handshakeStep();
            });
        }
        if (err == SSL_ERROR_WANT_WRITE)
        {
            return flush_p.then([this]() { return handshakeStep(); });
        }

        std::string details = sslErrors();
        return flush_p.then([details = std::move(details)]() -> kj::Promise<void>
        {
            KJ_FAIL_REQUIRE("PurePQTlsAsyncIoStream: Pure-PQ mTLS handshake rejected", details.c_str());
        });
    }

    kj::Promise<size_t> tryReadLoop(kj::byte * buf, size_t done, size_t min_bytes, size_t max_bytes)
    {
        if (done >= min_bytes && (done > 0 || min_bytes == 0))
            return done;

        ERR_clear_error();
        int n = SSL_read(ssl.get(), buf + done, static_cast<int>(max_bytes - done));
        auto flush_p = flushWriteBio();

        if (n > 0)
        {
            size_t next_done = done + static_cast<size_t>(n);
            if (next_done >= min_bytes)
                return flush_p.then([next_done]() { return next_done; });
            return flush_p.then([this, buf, next_done, min_bytes, max_bytes]()
            {
                return tryReadLoop(buf, next_done, min_bytes, max_bytes);
            });
        }

        int err = SSL_get_error(ssl.get(), n);
        if (err == SSL_ERROR_ZERO_RETURN)
            return flush_p.then([done]() { return done; });

        if (err == SSL_ERROR_WANT_READ)
        {
            return flush_p.then([this]() { return fillReadBio(); }).then([this, buf, done, min_bytes, max_bytes](bool got_data) -> kj::Promise<size_t>
            {
                if (!got_data)
                    return done;
                return tryReadLoop(buf, done, min_bytes, max_bytes);
            });
        }
        if (err == SSL_ERROR_WANT_WRITE)
        {
            return flush_p.then([this, buf, done, min_bytes, max_bytes]()
            {
                return tryReadLoop(buf, done, min_bytes, max_bytes);
            });
        }

        /// Peer closed uncleanly or TLS record error.
        if (done > 0)
            return flush_p.then([done]() { return done; });
        std::string details = sslErrors();
        return flush_p.then([details = std::move(details)]() -> size_t
        {
            KJ_FAIL_REQUIRE("PurePQTlsAsyncIoStream: TLS read error", details.c_str());
        });
    }

    kj::Promise<void> writeBytes(kj::ArrayPtr<const kj::byte> buf, size_t offset)
    {
        if (offset >= buf.size())
            return kj::READY_NOW;

        ERR_clear_error();
        int n = SSL_write(ssl.get(), buf.begin() + offset, static_cast<int>(buf.size() - offset));
        auto flush_p = flushWriteBio();
        if (n > 0)
        {
            size_t next_off = offset + static_cast<size_t>(n);
            if (next_off >= buf.size())
                return flush_p;
            return flush_p.then([this, buf, next_off]() { return writeBytes(buf, next_off); });
        }

        int err = SSL_get_error(ssl.get(), n);
        if (err == SSL_ERROR_WANT_WRITE)
            return flush_p.then([this, buf, offset]() { return writeBytes(buf, offset); });
        if (err == SSL_ERROR_WANT_READ)
        {
            return flush_p.then([this]() { return fillReadBio(); }).then([this, buf, offset](bool got_data) -> kj::Promise<void>
            {
                KJ_REQUIRE(got_data, "PurePQTlsAsyncIoStream: peer closed during TLS write");
                return writeBytes(buf, offset);
            });
        }

        std::string details = sslErrors();
        return flush_p.then([details = std::move(details)]() -> kj::Promise<void>
        {
            KJ_FAIL_REQUIRE("PurePQTlsAsyncIoStream: TLS write error", details.c_str());
        });
    }

    kj::Own<kj::AsyncIoStream> inner;
    PurePQTLSConfig tls_cfg;
    bool is_server = true;
    SSLPtr ssl;
    BIO * rbio = nullptr; /// owned by ssl
    BIO * wbio = nullptr; /// owned by ssl
    PurePQHandshakeInfo handshake_info;
    bool write_shutdown = false;
    bool write_chain_active = false;
    kj::Promise<void> write_chain = kj::READY_NOW;
    kj::byte rx_scratch[16384]{};
};

}

#endif
