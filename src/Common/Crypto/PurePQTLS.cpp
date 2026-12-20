#include <Common/Crypto/PurePQTLS.h>
#include <Common/Exception.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <sstream>

#if USE_SSL
#    include <openssl/asn1.h>
#    include <openssl/bio.h>
#    include <openssl/core_names.h>
#    include <openssl/err.h>
#    include <openssl/evp.h>
#    include <openssl/params.h>
#    include <openssl/pem.h>
#    include <openssl/x509.h>
#    include <openssl/x509v3.h>
#endif

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int OPENSSL_ERROR;
    extern const int SUPPORT_IS_DISABLED;
}

namespace
{

String trimAscii(std::string_view sv)
{
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())))
        sv.remove_prefix(1);
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())))
        sv.remove_suffix(1);
    return String(sv);
}

bool iequals(std::string_view a, std::string_view b)
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

String effectiveGroups(const PurePQTLSConfig & cfg)
{
    if (!cfg.groups_override.empty())
        return cfg.groups_override;
    return "MLKEM1024";
}

String effectiveSigalgs(const PurePQTLSConfig & cfg)
{
    if (!cfg.sigalgs_override.empty())
        return cfg.sigalgs_override;
    return "mldsa65:mldsa87";
}

#if USE_SSL

String openSSLErrorString()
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
    return out.empty() ? "unknown OpenSSL error" : out;
}

using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using EvpPkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;
using EvpPkeyCtxPtr = std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)>;
using EvpSigPtr = std::unique_ptr<EVP_SIGNATURE, decltype(&EVP_SIGNATURE_free)>;
using X509ExtPtr = std::unique_ptr<X509_EXTENSION, decltype(&X509_EXTENSION_free)>;

void loadCertChainFromPEM(SSL_CTX * ctx, const String & pem)
{
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
    if (!bio)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to allocate BIO for certificate PEM");

    X509Ptr leaf(PEM_read_bio_X509_AUX(bio.get(), nullptr, nullptr, nullptr), &X509_free);
    if (!leaf)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to parse leaf certificate PEM: {}", openSSLErrorString());

    if (SSL_CTX_use_certificate(ctx, leaf.get()) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_use_certificate failed: {}", openSSLErrorString());

    while (true)
    {
        ERR_clear_error();
        X509 * extra = PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr);
        if (!extra)
        {
            ERR_clear_error();
            break;
        }
        if (SSL_CTX_add_extra_chain_cert(ctx, extra) != 1)
        {
            X509_free(extra);
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_add_extra_chain_cert failed: {}", openSSLErrorString());
        }
    }
}

void loadPrivateKeyFromPEM(SSL_CTX * ctx, const String & pem)
{
    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
    if (!bio)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to allocate BIO for private key PEM");

    EvpPkeyPtr pkey(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr), &EVP_PKEY_free);
    if (!pkey)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to parse private key PEM: {}", openSSLErrorString());

    if (SSL_CTX_use_PrivateKey(ctx, pkey.get()) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_use_PrivateKey failed: {}", openSSLErrorString());
}

void loadCAFromPEM(SSL_CTX * ctx, const String & pem)
{
    X509_STORE * store = SSL_CTX_get_cert_store(ctx);
    if (!store)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_get_cert_store returned null");

    BioPtr bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), &BIO_free);
    if (!bio)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to allocate BIO for CA PEM");

    size_t loaded = 0;
    while (true)
    {
        ERR_clear_error();
        X509Ptr cert(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr), &X509_free);
        if (!cert)
        {
            ERR_clear_error();
            break;
        }
        EvpPkeyPtr ca_pub(X509_get_pubkey(cert.get()), &EVP_PKEY_free);
        if (!ca_pub || (EVP_PKEY_is_a(ca_pub.get(), "ML-DSA-65") != 1 && EVP_PKEY_is_a(ca_pub.get(), "ML-DSA-87") != 1))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "PurePQTLS: CA certificate must use FIPS 204 ML-DSA-65 or ML-DSA-87");
        if (X509_STORE_add_cert(store, cert.get()) != 1)
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: X509_STORE_add_cert failed: {}", openSSLErrorString());
        ++loaded;
    }
    if (loaded == 0)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: no CA certificates found in PEM");
}

void loadCredentialsIntoContext(SSL_CTX * ctx, const PurePQTLSConfig & cfg, bool required)
{
    const bool has_cert = !cfg.cert_pem.empty() || !cfg.cert_file.empty();
    const bool has_key = !cfg.key_pem.empty() || !cfg.key_file.empty();
    if (!has_cert && !has_key)
    {
        if (required)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: certificate and private key are required");
        return;
    }
    if (!has_cert || !has_key)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: both certificate and private key must be provided");

    if (!cfg.cert_pem.empty())
        loadCertChainFromPEM(ctx, cfg.cert_pem);
    else if (SSL_CTX_use_certificate_chain_file(ctx, cfg.cert_file.c_str()) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to load cert_file '{}': {}", cfg.cert_file, openSSLErrorString());

    if (!cfg.key_pem.empty())
        loadPrivateKeyFromPEM(ctx, cfg.key_pem);
    else if (SSL_CTX_use_PrivateKey_file(ctx, cfg.key_file.c_str(), SSL_FILETYPE_PEM) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to load key_file '{}': {}", cfg.key_file, openSSLErrorString());

    if (SSL_CTX_check_private_key(ctx) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: private key does not match certificate: {}", openSSLErrorString());

    /// Fail-closed check: local workload leaf certificate MUST use FIPS 204 ML-DSA-65.
    {
        X509 * local_cert = SSL_CTX_get0_certificate(ctx);
        if (!local_cert)
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to inspect loaded certificate");
        EvpPkeyPtr pub(X509_get_pubkey(local_cert), &EVP_PKEY_free);
        if (!pub || EVP_PKEY_is_a(pub.get(), "ML-DSA-65") != 1)
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "PurePQTLS: loaded leaf certificate key must be FIPS 204 ML-DSA-65 (classical, ML-DSA-44, and non-ML-DSA-65 leaves are forbidden)");
    }
}

void loadCAIntoContext(SSL_CTX * ctx, const PurePQTLSConfig & cfg, bool required)
{
    if (!cfg.ca_pem.empty())
    {
        loadCAFromPEM(ctx, cfg.ca_pem);
    }
    else if (!cfg.ca_file.empty())
    {
        if (SSL_CTX_load_verify_locations(ctx, cfg.ca_file.c_str(), nullptr) != 1)
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to load ca_file '{}': {}", cfg.ca_file, openSSLErrorString());
    }
    else if (required)
    {
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: ca_file or ca_pem is required for peer certificate verification");
    }
}

void configurePQAlgorithms(SSL_CTX * ctx, const PurePQTLSConfig & cfg)
{
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 || SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to pin TLS 1.3 protocol version: {}", openSSLErrorString());
    SSL_CTX_set_options(ctx, SSL_OP_NO_TICKET);

    const String groups = effectiveGroups(cfg);
    if (SSL_CTX_set1_groups_list(ctx, groups.c_str()) != 1)
        throw Exception(
            ErrorCodes::OPENSSL_ERROR,
            "PurePQTLS: failed to configure ML-KEM key exchange groups '{}': {}",
            groups,
            openSSLErrorString());

    const String sigalgs = effectiveSigalgs(cfg);
    if (SSL_CTX_set1_sigalgs_list(ctx, sigalgs.c_str()) != 1)
        throw Exception(
            ErrorCodes::OPENSSL_ERROR,
            "PurePQTLS: failed to configure FIPS 204 ML-DSA sigalgs '{}': {}",
            sigalgs,
            openSSLErrorString());

    if (SSL_CTX_set1_client_sigalgs_list(ctx, sigalgs.c_str()) != 1)
        throw Exception(
            ErrorCodes::OPENSSL_ERROR,
            "PurePQTLS: failed to configure FIPS 204 ML-DSA client sigalgs '{}': {}",
            sigalgs,
            openSSLErrorString());
}

String certToPEM(X509 * cert)
{
    BioPtr bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!bio || PEM_write_bio_X509(bio.get(), cert) != 1)
        return {};
    char * data = nullptr;
    const long len = BIO_get_mem_data(bio.get(), &data);
    return (data && len > 0) ? String(data, static_cast<size_t>(len)) : String{};
}

String pkeyToPEM(EVP_PKEY * pkey)
{
    BioPtr bio(BIO_new(BIO_s_mem()), &BIO_free);
    if (!bio || PEM_write_bio_PrivateKey(bio.get(), pkey, nullptr, nullptr, 0, nullptr, nullptr) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to serialize private key to PEM");
    char * data = nullptr;
    const long len = BIO_get_mem_data(bio.get(), &data);
    return (data && len > 0) ? String(data, static_cast<size_t>(len)) : String{};
}

String extractCommonName(X509 * cert)
{
    X509_NAME * subject = X509_get_subject_name(cert);
    if (!subject)
        return {};
    int idx = X509_NAME_get_index_by_NID(subject, NID_commonName, -1);
    if (idx < 0)
        return {};
    X509_NAME_ENTRY * entry = X509_NAME_get_entry(subject, idx);
    if (!entry)
        return {};
    ASN1_STRING * data = X509_NAME_ENTRY_get_data(entry);
    if (!data)
        return {};
    unsigned char * utf8 = nullptr;
    int len = ASN1_STRING_to_UTF8(&utf8, data);
    if (len < 0 || !utf8)
        return {};
    String result(reinterpret_cast<const char *>(utf8), static_cast<size_t>(len));
    OPENSSL_free(utf8);
    return result;
}

std::vector<String> extractSANDNS(X509 * cert)
{
    std::vector<String> out;
    auto * gens = static_cast<GENERAL_NAMES *>(X509_get_ext_d2i(cert, NID_subject_alt_name, nullptr, nullptr));
    if (!gens)
        return out;
    const int count = sk_GENERAL_NAME_num(gens);
    for (int i = 0; i < count; ++i)
    {
        const GENERAL_NAME * gen = sk_GENERAL_NAME_value(gens, i);
        if (gen && gen->type == GEN_DNS && gen->d.dNSName)
        {
            const unsigned char * s = ASN1_STRING_get0_data(gen->d.dNSName);
            const int l = ASN1_STRING_length(gen->d.dNSName);
            if (s && l > 0)
                out.emplace_back(reinterpret_cast<const char *>(s), static_cast<size_t>(l));
        }
    }
    GENERAL_NAMES_free(gens);
    return out;
}

void addV3Ext(X509 * cert, X509 * issuer, int nid, const char * value)
{
    X509V3_CTX ctx;
    X509V3_set_ctx_nodb(&ctx);
    X509V3_set_ctx(&ctx, issuer, cert, nullptr, nullptr, 0);
    X509ExtPtr ext(X509V3_EXT_conf_nid(nullptr, &ctx, nid, value), &X509_EXTENSION_free);
    if (!ext || X509_add_ext(cert, ext.get(), -1) != 1)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to add X509v3 extension '{}': {}", value, openSSLErrorString());
}

X509Ptr signTestCertificate(
    EVP_PKEY * subject_key,
    EVP_PKEY * issuer_key,
    X509 * issuer_cert,
    const String & cn,
    long serial,
    bool is_ca,
    bool is_server,
    bool use_mldsa)
{
    X509Ptr cert(X509_new(), &X509_free);
    if (!cert)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: X509_new failed");

    X509_set_version(cert.get(), 2);
    ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial);
    X509_gmtime_adj(X509_getm_notBefore(cert.get()), -3600);
    X509_gmtime_adj(X509_getm_notAfter(cert.get()), 86400 * 30);
    X509_set_pubkey(cert.get(), subject_key);

    X509_NAME * name = X509_get_subject_name(cert.get());
    X509_NAME_add_entry_by_txt(name, "O", MBSTRING_ASC, reinterpret_cast<const unsigned char *>("Hanzo AI"), -1, -1, 0);
    X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char *>(cn.c_str()), -1, -1, 0);

    X509_set_issuer_name(cert.get(), issuer_cert ? X509_get_subject_name(issuer_cert) : name);

    X509 * ext_issuer = issuer_cert ? issuer_cert : cert.get();
    if (is_ca)
    {
        addV3Ext(cert.get(), ext_issuer, NID_basic_constraints, "critical,CA:TRUE,pathlen:1");
        addV3Ext(cert.get(), ext_issuer, NID_key_usage, "critical,keyCertSign,cRLSign");
    }
    else
    {
        addV3Ext(cert.get(), ext_issuer, NID_basic_constraints, "critical,CA:FALSE");
        addV3Ext(cert.get(), ext_issuer, NID_key_usage, "critical,digitalSignature");
        addV3Ext(cert.get(), ext_issuer, NID_ext_key_usage, is_server ? "serverAuth" : "clientAuth");
        if (is_server)
        {
            String san = "DNS:" + cn + ",DNS:localhost,IP:127.0.0.1,IP:::1";
            addV3Ext(cert.get(), ext_issuer, NID_subject_alt_name, san.c_str());
        }
        else
        {
            String san = "DNS:" + cn;
            addV3Ext(cert.get(), ext_issuer, NID_subject_alt_name, san.c_str());
        }
    }

    /// ML-DSA is a pure signature algorithm and requires EVP_MD == nullptr in X509_sign.
    const EVP_MD * md = use_mldsa ? nullptr : EVP_sha256();
    if (X509_sign(cert.get(), issuer_key, md) <= 0)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: X509_sign failed: {}", openSSLErrorString());

    return cert;
}

#endif

} /// namespace

bool isAllowedPQGroupName(std::string_view group, bool /*pure_pq_only*/)
{
    if (group.empty())
        return false;

    static constexpr std::array<std::string_view, 2> STRICT_PURE_PQ_GROUPS = {
        "MLKEM1024", "ML-KEM-1024"
    };
    for (auto g : STRICT_PURE_PQ_GROUPS)
        if (iequals(group, g))
            return true;

    return false;
}

void validatePurePQTLSConfig(const PurePQTLSConfig & cfg, bool is_server)
{
    if (!cfg.enabled)
        return;

    if (!cfg.pure_pq)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "PurePQTLS: pure_pq=false is forbidden; strict Pure-PQ mTLS 1.3 (MLKEM1024 + ML-DSA-65) is unconditional");

    if (is_server && !cfg.require_client_cert)
        throw Exception(
            ErrorCodes::BAD_ARGUMENTS,
            "PurePQTLS: require_client_cert=false is forbidden on server (one-way TLS prohibited)");

    const String groups = effectiveGroups(cfg);
    std::stringstream ss(groups);
    String token;
    size_t count = 0;
    while (std::getline(ss, token, ':'))
    {
        String cleaned = trimAscii(token);
        if (cleaned.empty())
            continue;
        if (cleaned.starts_with('?') || cleaned.starts_with('*'))
            cleaned.erase(cleaned.begin());
        if (!isAllowedPQGroupName(cleaned, /*pure_pq_only=*/true))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "PurePQTLS: group '{}' is forbidden; only pure MLKEM1024 is allowed (hybrids and classical curves rejected fail-closed)",
                cleaned);
        ++count;
    }
    if (count == 0)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: empty ML-KEM groups list");

    if (is_server)
    {
        if (cfg.cert_file.empty() && cfg.cert_pem.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: server certificate is required when TLS is enabled");
        if (cfg.key_file.empty() && cfg.key_pem.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: server private key is required when TLS is enabled");
        if (cfg.ca_file.empty() && cfg.ca_pem.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: CA certificate is required for fail-closed mTLS client verification");
    }
    else
    {
        if (cfg.ca_file.empty() && cfg.ca_pem.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: CA certificate is required for server verification");
        if (cfg.require_client_cert)
        {
            if (cfg.cert_file.empty() && cfg.cert_pem.empty())
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: client certificate is required for mTLS");
            if (cfg.key_file.empty() && cfg.key_pem.empty())
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "PurePQTLS: client private key is required for mTLS");
        }
    }
}

#if USE_SSL

bool isMLDSAPublicKey(const EVP_PKEY * pkey)
{
    if (!pkey)
        return false;
    return EVP_PKEY_is_a(pkey, "ML-DSA-65") == 1
        || EVP_PKEY_is_a(pkey, "ML-DSA-87") == 1;
}

SSLContextPtr createPurePQTLSServerContext(const PurePQTLSConfig & cfg)
{
    validatePurePQTLSConfig(cfg, /*is_server=*/true);

    SSLContextPtr ctx(SSL_CTX_new(TLS_server_method()));
    if (!ctx)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_new(TLS_server_method) failed: {}", openSSLErrorString());

    configurePQAlgorithms(ctx.get(), cfg);
    loadCredentialsIntoContext(ctx.get(), cfg, /*required=*/true);
    loadCAIntoContext(ctx.get(), cfg, /*required=*/cfg.require_client_cert);

    if (cfg.require_client_cert)
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    else
        SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_NONE, nullptr);

    return ctx;
}

SSLContextPtr createPurePQTLSClientContext(const PurePQTLSConfig & cfg)
{
    validatePurePQTLSConfig(cfg, /*is_server=*/false);

    SSLContextPtr ctx(SSL_CTX_new(TLS_client_method()));
    if (!ctx)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: SSL_CTX_new(TLS_client_method) failed: {}", openSSLErrorString());

    configurePQAlgorithms(ctx.get(), cfg);
    loadCAIntoContext(ctx.get(), cfg, /*required=*/true);
    loadCredentialsIntoContext(ctx.get(), cfg, /*required=*/cfg.require_client_cert);
    SSL_CTX_set_verify(ctx.get(), SSL_VERIFY_PEER, nullptr);

    return ctx;
}

PurePQHandshakeInfo verifyNegotiatedPurePQTLS(SSL * ssl, const PurePQTLSConfig & cfg, bool is_server)
{
    if (!ssl)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: null SSL handle");

    if (SSL_version(ssl) != TLS1_3_VERSION)
        throw Exception(
            ErrorCodes::OPENSSL_ERROR,
            "PurePQTLS: rejected non-TLS-1.3 protocol '{}'",
            SSL_get_version(ssl) ? SSL_get_version(ssl) : "unknown");

    PurePQHandshakeInfo info;
    info.protocol = SSL_get_version(ssl) ? SSL_get_version(ssl) : "";
    info.cipher = SSL_get_cipher_name(ssl) ? SSL_get_cipher_name(ssl) : "";

    const char * group_cstr = SSL_get0_group_name(ssl);
    if (!group_cstr)
    {
        int group_nid = SSL_get_negotiated_group(ssl);
        if (group_nid != NID_undef)
            group_cstr = SSL_group_to_name(ssl, group_nid);
    }
    info.group_name = group_cstr ? String(group_cstr) : String{};

    if (!isAllowedPQGroupName(info.group_name, cfg.pure_pq))
        throw Exception(
            ErrorCodes::OPENSSL_ERROR,
            "PurePQTLS: rejected negotiated key exchange group '{}' (pure_pq={})",
            info.group_name.empty() ? "<none>" : info.group_name,
            cfg.pure_pq);

    const bool must_verify_peer = !is_server || cfg.require_client_cert;
    X509Ptr peer(SSL_get1_peer_certificate(ssl), &X509_free);
    if (must_verify_peer)
    {
        if (!peer)
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: peer did not present a certificate (mTLS required)");

        long vr = SSL_get_verify_result(ssl);
        if (vr != X509_V_OK)
            throw Exception(
                ErrorCodes::OPENSSL_ERROR,
                "PurePQTLS: peer certificate verification failed: {}",
                X509_verify_cert_error_string(vr));
    }

    if (peer)
    {
        EvpPkeyPtr pkey(X509_get_pubkey(peer.get()), &EVP_PKEY_free);
        if (!pkey)
            throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: failed to extract peer public key");

        const char * key_type = EVP_PKEY_get0_type_name(pkey.get());
        info.peer_pubkey_alg = key_type ? String(key_type) : String{};

        if (EVP_PKEY_is_a(pkey.get(), "ML-DSA-65") != 1)
            throw Exception(
                ErrorCodes::OPENSSL_ERROR,
                "PurePQTLS: rejected non-ML-DSA-65 peer leaf certificate key algorithm '{}'",
                info.peer_pubkey_alg.empty() ? "<unknown>" : info.peer_pubkey_alg);

        info.peer_subject_cn = extractCommonName(peer.get());
        info.peer_san_dns = extractSANDNS(peer.get());
        info.peer_cert_pem = certToPEM(peer.get());
    }

    return info;
}

bool verifyMLDSA65Signature(
    std::span<const uint8_t> pubkey_raw,
    std::span<const uint8_t> message,
    std::span<const uint8_t> signature,
    std::string_view fips_context)
{
    if (pubkey_raw.empty() || signature.empty())
        return false;

    EvpPkeyPtr pkey(
        EVP_PKEY_new_raw_public_key_ex(nullptr, "ML-DSA-65", nullptr, pubkey_raw.data(), pubkey_raw.size()),
        &EVP_PKEY_free);
    if (!pkey)
    {
        ERR_clear_error();
        return false;
    }

    EvpPkeyCtxPtr pctx(EVP_PKEY_CTX_new_from_pkey(nullptr, pkey.get(), nullptr), &EVP_PKEY_CTX_free);
    if (!pctx)
    {
        ERR_clear_error();
        return false;
    }

    EvpSigPtr sig_alg(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), &EVP_SIGNATURE_free);
    if (!sig_alg)
    {
        ERR_clear_error();
        return false;
    }

    std::array<OSSL_PARAM, 2> params = {
        OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char *>(fips_context.data()),
            fips_context.size()),
        OSSL_PARAM_construct_end()
    };

    if (EVP_PKEY_verify_message_init(pctx.get(), sig_alg.get(), fips_context.empty() ? nullptr : params.data()) <= 0)
    {
        ERR_clear_error();
        return false;
    }

    int rc = EVP_PKEY_verify(
        pctx.get(),
        signature.data(),
        signature.size(),
        message.data(),
        message.size());
    if (rc != 1)
    {
        ERR_clear_error();
        return false;
    }
    return true;
}

std::vector<uint8_t> signMLDSA65Message(
    EVP_PKEY * privkey,
    std::span<const uint8_t> message,
    std::string_view fips_context)
{
    if (!privkey)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "signMLDSA65Message: null private key");

    EvpPkeyCtxPtr pctx(EVP_PKEY_CTX_new_from_pkey(nullptr, privkey, nullptr), &EVP_PKEY_CTX_free);
    if (!pctx)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "signMLDSA65Message: EVP_PKEY_CTX_new_from_pkey failed");

    EvpSigPtr sig_alg(EVP_SIGNATURE_fetch(nullptr, "ML-DSA-65", nullptr), &EVP_SIGNATURE_free);
    if (!sig_alg)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "signMLDSA65Message: EVP_SIGNATURE_fetch(ML-DSA-65) failed");

    std::array<OSSL_PARAM, 2> params = {
        OSSL_PARAM_construct_octet_string(
            OSSL_SIGNATURE_PARAM_CONTEXT_STRING,
            const_cast<char *>(fips_context.data()),
            fips_context.size()),
        OSSL_PARAM_construct_end()
    };

    if (EVP_PKEY_sign_message_init(pctx.get(), sig_alg.get(), fips_context.empty() ? nullptr : params.data()) <= 0)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "signMLDSA65Message: EVP_PKEY_sign_message_init failed: {}", openSSLErrorString());

    size_t sig_len = 0;
    if (EVP_PKEY_sign(pctx.get(), nullptr, &sig_len, message.data(), message.size()) <= 0)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "signMLDSA65Message: EVP_PKEY_sign size query failed: {}", openSSLErrorString());

    std::vector<uint8_t> sig(sig_len);
    if (EVP_PKEY_sign(pctx.get(), sig.data(), &sig_len, message.data(), message.size()) <= 0)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "signMLDSA65Message: EVP_PKEY_sign failed: {}", openSSLErrorString());
    sig.resize(sig_len);
    return sig;
}

EphemeralPQPKI generateEphemeralPurePQPKI(const String & server_cn, const String & client_cn)
{
    EvpPkeyPtr ca_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-DSA-65"), &EVP_PKEY_free);
    EvpPkeyPtr server_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-DSA-65"), &EVP_PKEY_free);
    EvpPkeyPtr client_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ML-DSA-65"), &EVP_PKEY_free);
    if (!ca_key || !server_key || !client_key)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: ML-DSA-65 keygen failed: {}", openSSLErrorString());

    auto ca_cert = signTestCertificate(ca_key.get(), ca_key.get(), nullptr, "hanzo-pure-pq-test-ca", 1, /*is_ca=*/true, false, /*use_mldsa=*/true);
    auto server_cert = signTestCertificate(server_key.get(), ca_key.get(), ca_cert.get(), server_cn, 2, /*is_ca=*/false, /*is_server=*/true, /*use_mldsa=*/true);
    auto client_cert = signTestCertificate(client_key.get(), ca_key.get(), ca_cert.get(), client_cn, 3, /*is_ca=*/false, /*is_server=*/false, /*use_mldsa=*/true);

    return EphemeralPQPKI{
        .ca_cert_pem = certToPEM(ca_cert.get()),
        .ca_key_pem = pkeyToPEM(ca_key.get()),
        .server_cert_pem = certToPEM(server_cert.get()),
        .server_key_pem = pkeyToPEM(server_key.get()),
        .client_cert_pem = certToPEM(client_cert.get()),
        .client_key_pem = pkeyToPEM(client_key.get()),
    };
}

EphemeralPQPKI generateEphemeralClassicalP256PKI(const String & server_cn, const String & client_cn)
{
    EvpPkeyPtr ca_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), &EVP_PKEY_free);
    EvpPkeyPtr server_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), &EVP_PKEY_free);
    EvpPkeyPtr client_key(EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256"), &EVP_PKEY_free);
    if (!ca_key || !server_key || !client_key)
        throw Exception(ErrorCodes::OPENSSL_ERROR, "PurePQTLS: P-256 keygen failed: {}", openSSLErrorString());

    auto ca_cert = signTestCertificate(ca_key.get(), ca_key.get(), nullptr, "p256-test-ca", 1, /*is_ca=*/true, false, /*use_mldsa=*/false);
    auto server_cert = signTestCertificate(server_key.get(), ca_key.get(), ca_cert.get(), server_cn, 2, /*is_ca=*/false, /*is_server=*/true, /*use_mldsa=*/false);
    auto client_cert = signTestCertificate(client_key.get(), ca_key.get(), ca_cert.get(), client_cn, 3, /*is_ca=*/false, /*is_server=*/false, /*use_mldsa=*/false);

    return EphemeralPQPKI{
        .ca_cert_pem = certToPEM(ca_cert.get()),
        .ca_key_pem = pkeyToPEM(ca_key.get()),
        .server_cert_pem = certToPEM(server_cert.get()),
        .server_key_pem = pkeyToPEM(server_key.get()),
        .client_cert_pem = certToPEM(client_cert.get()),
        .client_key_pem = pkeyToPEM(client_key.get()),
    };
}

#endif

}
