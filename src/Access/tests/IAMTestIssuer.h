#pragma once

/// Test fixtures shared by the IAM gtests: freshly generated signing keys, their JWKS, an issuer the
/// verifier fetches from in memory, and honest access tokens to sign. Nothing here is a real credential.

#include <Access/IAMVerifier.h>

#include <jwt-cpp/jwt.h>
#include <openssl/bio.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/pem.h>

#include <chrono>
#include <memory>
#include <set>
#include <stdexcept>
#include <vector>


namespace DB::IAMTest
{

inline const String issuer = "https://iam.test";
inline const String audience = "datastore";

/// A freshly generated signing key: its private half signs test tokens, its public half is its JWK.
struct TestKey
{
    String kid;
    String algorithm;
    String private_pem;
    String public_pem;
    String jwk;
};

inline String base64url(const String & raw)
{
    return jwt::base::trim<jwt::alphabet::base64url>(jwt::base::encode<jwt::alphabet::base64url>(raw));
}

inline String bnBytes(EVP_PKEY * pkey, const char * name)
{
    BIGNUM * bn = nullptr;
    if (!EVP_PKEY_get_bn_param(pkey, name, &bn))
        throw std::runtime_error("EVP_PKEY_get_bn_param");
    String raw(static_cast<size_t>(BN_num_bytes(bn)), '\0');
    BN_bn2bin(bn, reinterpret_cast<unsigned char *>(raw.data()));
    BN_free(bn);
    return raw;
}

inline String pem(EVP_PKEY * pkey, bool private_half)
{
    std::unique_ptr<BIO, decltype(&BIO_free_all)> bio(BIO_new(BIO_s_mem()), BIO_free_all);
    const int ok = private_half ? PEM_write_bio_PrivateKey(bio.get(), pkey, nullptr, nullptr, 0, nullptr, nullptr)
                                : PEM_write_bio_PUBKEY(bio.get(), pkey);
    if (!ok)
        throw std::runtime_error("PEM_write_bio");
    char * data = nullptr;
    const long size = BIO_get_mem_data(bio.get(), &data);
    return String(data, static_cast<size_t>(size));
}

inline TestKey makeKey(const String & kid, const String & algorithm)
{
    EVP_PKEY * raw = nullptr;
    if (algorithm == "RS256")
        raw = EVP_PKEY_Q_keygen(nullptr, nullptr, "RSA", static_cast<size_t>(2048));
    else if (algorithm == "ES256")
        raw = EVP_PKEY_Q_keygen(nullptr, nullptr, "EC", "P-256");
    else
        raw = EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519");
    std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(raw, EVP_PKEY_free);
    if (!pkey)
        throw std::runtime_error("EVP_PKEY_Q_keygen");

    TestKey key{kid, algorithm, pem(pkey.get(), true), pem(pkey.get(), false), {}};
    const String head = R"({"kid":")" + kid + R"(","use":"sig",)";
    if (algorithm == "RS256")
    {
        key.jwk = head + R"("kty":"RSA","alg":"RS256","n":")" + base64url(bnBytes(pkey.get(), "n"))
            + R"(","e":")" + base64url(bnBytes(pkey.get(), "e")) + R"("})";
    }
    else if (algorithm == "ES256")
    {
        unsigned char point[65];
        size_t size = 0;
        if (!EVP_PKEY_get_octet_string_param(pkey.get(), OSSL_PKEY_PARAM_ENCODED_PUBLIC_KEY, point, sizeof(point), &size) || size != 65)
            throw std::runtime_error("EC public point");
        const String raw_point(reinterpret_cast<const char *>(point), size);
        key.jwk = head + R"("kty":"EC","crv":"P-256","alg":"ES256","x":")" + base64url(raw_point.substr(1, 32))
            + R"(","y":")" + base64url(raw_point.substr(33, 32)) + R"("})";
    }
    else
    {
        unsigned char x[32];
        size_t size = sizeof(x);
        if (!EVP_PKEY_get_raw_public_key(pkey.get(), x, &size) || size != 32)
            throw std::runtime_error("Ed25519 public key");
        key.jwk = head + R"("kty":"OKP","crv":"Ed25519","alg":"EdDSA","x":")"
            + base64url(String(reinterpret_cast<const char *>(x), size)) + R"("})";
    }
    return key;
}

inline String jwks(const std::vector<const TestKey *> & keys)
{
    String out = R"({"keys":[)";
    for (size_t i = 0; i < keys.size(); ++i)
        out += (i ? "," : "") + keys[i]->jwk;
    return out + "]}";
}

/// The issuer as the verifier sees it: a discovery document, a JWKS, and a count of requests.
struct TestIssuer
{
    String discovery = R"({"issuer":")" + issuer + R"(","jwks_uri":")" + issuer + R"(/v1/iam/.well-known/jwks"})";
    String keys;
    bool down = false;
    size_t jwks_fetches = 0;

    IAMVerifier::Fetch fetch()
    {
        return [this](const String & url) -> String
        {
            if (down)
                throw std::runtime_error("connection refused");
            if (url == issuer + "/.well-known/openid-configuration")
                return discovery;
            if (url == issuer + "/v1/iam/.well-known/jwks")
            {
                ++jwks_fetches;
                return keys;
            }
            throw std::runtime_error("unexpected URL " + url);
        };
    }
};

using Clock = std::chrono::system_clock;

using Builder = decltype(jwt::create());

/// A signed `orgs` claim: the membership set, home org first, each `{"org": ..., "role": "member"}`.
inline picojson::value memberships(const std::vector<String> & orgs)
{
    picojson::array set;
    for (const auto & org : orgs)
    {
        picojson::object membership;
        membership["org"] = picojson::value(org);
        membership["role"] = picojson::value(String("member"));
        set.emplace_back(membership);
    }
    return picojson::value(set);
}

/// Claims an honest IAM access token carries for `acme/alice`, home org `acme`, minted through an
/// application of another org (so `owner`, the application's org, is `hanzo`); `omit` names claims
/// to leave out.
inline Builder claims(const TestKey & key, const std::set<String> & omit = {})
{
    auto token = jwt::create();
    if (!omit.contains("kid"))
        token.set_key_id(key.kid);
    token.set_issuer(issuer).set_issued_at(Clock::now());
    if (!omit.contains("aud"))
        token.set_audience(audience);
    if (!omit.contains("sub"))
        token.set_subject("acme/alice");
    if (!omit.contains("exp"))
        token.set_expires_at(Clock::now() + std::chrono::minutes(10));
    if (!omit.contains("orgs"))
        token.set_payload_claim("orgs", memberships({"acme"}));
    token.set_payload_claim("owner", jwt::claim(String("hanzo")));
    token.set_payload_claim("azp", jwt::claim(String("acme-console")));
    token.set_payload_claim("tokenType", jwt::claim(String("access-token")));
    return token;
}

inline String sign(const Builder & token, const TestKey & key)
{
    if (key.algorithm == "RS256")
        return token.sign(jwt::algorithm::rs256("", key.private_pem));
    if (key.algorithm == "ES256")
        return token.sign(jwt::algorithm::es256("", key.private_pem));
    return token.sign(jwt::algorithm::ed25519("", key.private_pem));
}

}
