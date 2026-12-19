#pragma once

#include "config.h"

#include <base/types.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#if USE_SSL
#    include <openssl/evp.h>
#    include <openssl/ssl.h>
#endif

namespace DB
{

/// Configuration for fail-closed Pure-PQ mTLS 1.3 (FIPS 203 ML-KEM + FIPS 204 ML-DSA)
/// shared between Coordination::QuasarClient and DB::ZapServer.
struct PurePQTLSConfig
{
    bool enabled = false;
    /// When true (default), strictly enforces pure post-quantum MLKEM1024 + ML-DSA-65/87/44.
    /// When false (and enabled == true), allows PQ+hybrid (MLKEM1024:X25519MLKEM768) while
    /// still rejecting all classical-only key exchange groups (P-256, P-384, X25519, etc.).
    bool pure_pq = true;
    /// Require and verify a client certificate (mTLS). Default: true.
    bool require_client_cert = true;

    /// File paths (production) or inline PEM buffers (tests / KMS memory-loaded secrets).
    String cert_file;
    String key_file;
    String ca_file;

    String cert_pem;
    String key_pem;
    String ca_pem;

    /// Expected server SNI / hostname on client connections.
    String server_name;

    /// Optional explicit OpenSSL groups / sigalgs override. Validated fail-closed to forbid
    /// classical-only curves/groups (P-256, prime256v1, secp256r1, X25519, etc.).
    String groups_override;
    String sigalgs_override;

    bool operator==(const PurePQTLSConfig &) const = default;
};

struct PurePQHandshakeInfo
{
    String protocol;
    String cipher;
    String group_name;
    String peer_pubkey_alg;
    String peer_subject_cn;
    std::vector<String> peer_san_dns;
    String peer_cert_pem;
};

/// Returns true iff `group` is a permitted ML-KEM group (pure ML-KEM when `pure_pq_only` is true,
/// or ML-KEM / ML-KEM-hybrid when `pure_pq_only` is false). Rejects P-256, X25519, etc.
bool isAllowedPQGroupName(std::string_view group, bool pure_pq_only);

/// Validates `cfg` fail-closed. Throws DB::Exception on forbidden classical groups or missing
/// required certificate/key/CA material when `cfg.enabled` is true.
void validatePurePQTLSConfig(const PurePQTLSConfig & cfg, bool is_server);

#if USE_SSL

struct SSLCtxDeleter
{
    void operator()(SSL_CTX * ctx) const noexcept
    {
        if (ctx)
            SSL_CTX_free(ctx);
    }
};

struct SSLDeleter
{
    void operator()(SSL * ssl) const noexcept
    {
        if (ssl)
            SSL_free(ssl);
    }
};

using SSLContextPtr = std::unique_ptr<SSL_CTX, SSLCtxDeleter>;
using SSLPtr = std::unique_ptr<SSL, SSLDeleter>;

/// Returns true iff `pkey` is a FIPS 204 ML-DSA key (ML-DSA-44 / ML-DSA-65 / ML-DSA-87).
bool isMLDSAPublicKey(const EVP_PKEY * pkey);

/// Creates a fail-closed TLS 1.3 Pure-PQ server SSL_CTX.
SSLContextPtr createPurePQTLSServerContext(const PurePQTLSConfig & cfg);

/// Creates a fail-closed TLS 1.3 Pure-PQ client SSL_CTX.
SSLContextPtr createPurePQTLSClientContext(const PurePQTLSConfig & cfg);

/// Verifies post-handshake invariants fail-closed (TLS 1.3, ML-KEM group, verified peer ML-DSA cert).
/// Throws DB::Exception if any invariant is violated.
PurePQHandshakeInfo verifyNegotiatedPurePQTLS(SSL * ssl, const PurePQTLSConfig & cfg, bool is_server);

/// Default FIPS 204 context string matching hanzoai/ha/quasar/quasar.go (`quasarFIPSContext`).
inline constexpr std::string_view QUASAR_FIPS_MLDSA_CONTEXT = "Hanzo/HA/Quasar/v1";

/// Verifies a FIPS 204 ML-DSA-65 signature over `message` with `fips_context` against a raw
/// 1952-byte ML-DSA-65 public key (matching lux.network/crypto/mldsa MLDSA65.VerifySignatureCtx).
bool verifyMLDSA65Signature(
    std::span<const uint8_t> pubkey_raw,
    std::span<const uint8_t> message,
    std::span<const uint8_t> signature,
    std::string_view fips_context = QUASAR_FIPS_MLDSA_CONTEXT);

/// Signs `message` with a FIPS 204 ML-DSA-65 private key and context string.
std::vector<uint8_t> signMLDSA65Message(
    EVP_PKEY * privkey,
    std::span<const uint8_t> message,
    std::string_view fips_context = QUASAR_FIPS_MLDSA_CONTEXT);

/// Ephemeral in-memory PKI bundle for unit tests and self-contained verification.
struct EphemeralPQPKI
{
    String ca_cert_pem;
    String ca_key_pem;
    String server_cert_pem;
    String server_key_pem;
    String client_cert_pem;
    String client_key_pem;
};

/// Generates an in-memory FIPS 204 ML-DSA-65 CA + server cert + client cert.
EphemeralPQPKI generateEphemeralPurePQPKI(
    const String & server_cn = "localhost",
    const String & client_cn = "datastore-client");

/// Generates an in-memory classical P-256 (ECDSA prime256v1) CA + server + client cert
/// for negative fail-closed rejection tests.
EphemeralPQPKI generateEphemeralClassicalP256PKI(
    const String & server_cn = "localhost",
    const String & client_cn = "p256-client");

#endif

}
