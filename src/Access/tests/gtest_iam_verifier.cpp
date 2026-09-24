#include "config.h"

#if USE_JWT_CPP && USE_SSL

#include <Access/IAMVerifier.h>
#include <Access/tests/IAMTestIssuer.h>
#include <Common/Exception.h>

#include <gtest/gtest.h>

using namespace DB;
using namespace DB::IAMTest;

namespace DB::ErrorCodes
{
    extern const int AUTHENTICATION_FAILED;
}

namespace
{

/// Asserts that `token` is refused, and refused as an authentication failure.
void expectRejected(const IAMVerifier & verifier, const String & token)
{
    try
    {
        verifier.verify(token);
        FAIL() << "token was accepted";
    }
    catch (const Exception & e)
    {
        EXPECT_EQ(e.code(), ErrorCodes::AUTHENTICATION_FAILED) << e.message();
    }
}

class IAMVerifierTest : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        rsa = std::make_unique<TestKey>(makeKey("cert-rsa", "RS256"));
        ec = std::make_unique<TestKey>(makeKey("cert-ec", "ES256"));
        ed = std::make_unique<TestKey>(makeKey("cert-ed", "EdDSA"));
        other_rsa = std::make_unique<TestKey>(makeKey("cert-rsa", "RS256"));  /// same kid, different key
    }

    void SetUp() override { test_issuer.keys = jwks({rsa.get(), ec.get(), ed.get()}); }

    IAMVerifier makeVerifier(std::chrono::seconds min_refresh = std::chrono::seconds(30))
    {
        IAMVerifier::Params params;
        params.issuer = issuer;
        params.audience = audience;
        params.min_refresh = min_refresh;
        return IAMVerifier(params, test_issuer.fetch());
    }

    static inline std::unique_ptr<TestKey> rsa;
    static inline std::unique_ptr<TestKey> ec;
    static inline std::unique_ptr<TestKey> ed;
    static inline std::unique_ptr<TestKey> other_rsa;
    TestIssuer test_issuer;
};

}


TEST_F(IAMVerifierTest, AcceptsEachAllowedAlgorithm)
{
    auto verifier = makeVerifier();
    for (const auto * key : {rsa.get(), ec.get(), ed.get()})
    {
        const auto identity = verifier.verify(sign(claims(*key), *key));
        EXPECT_EQ(identity.subject, "acme/alice") << key->algorithm;
        EXPECT_EQ(identity.org, "acme");
        EXPECT_EQ(identity.application, "acme-console");
        EXPECT_FALSE(identity.program);
        EXPECT_GT(identity.expires_at, Clock::to_time_t(Clock::now()));
    }
    /// One discovery, one JWKS: the keys are cached.
    EXPECT_EQ(test_issuer.jwks_fetches, 1u);
}

TEST_F(IAMVerifierTest, ReadsProgramTokens)
{
    auto verifier = makeVerifier();
    const auto identity = verifier.verify(sign(
        claims(*rsa).set_subject("admin/events").set_payload_claim("type", jwt::claim(String("application")))
            .set_payload_claim("azp", jwt::claim(String("hanzo-cloud"))).set_payload_claim("owner", jwt::claim(String("hanzo"))),
        *rsa));
    EXPECT_TRUE(identity.program);
    EXPECT_EQ(identity.application, "hanzo-cloud");
    EXPECT_EQ(identity.org, "hanzo");
}

TEST_F(IAMVerifierTest, AcceptsAudienceArrayAndTokenWithoutOrg)
{
    auto verifier = makeVerifier();
    picojson::array audiences{picojson::value("console"), picojson::value(audience)};
    const auto identity = verifier.verify(sign(claims(*rsa, {"owner"}).set_audience(audiences), *rsa));
    EXPECT_EQ(identity.org, "");
}

TEST_F(IAMVerifierTest, RejectsWrongIssuerAndAudience)
{
    auto verifier = makeVerifier();
    expectRejected(verifier, sign(claims(*rsa).set_issuer("https://evil.test"), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_issuer(issuer + "/"), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_audience("console"), *rsa));
    expectRejected(verifier, sign(claims(*rsa, {"aud"}), *rsa));
}

TEST_F(IAMVerifierTest, RejectsBadTimes)
{
    auto verifier = makeVerifier();
    const auto now = Clock::now();
    /// Expired beyond the one-minute leeway.
    expectRejected(verifier, sign(claims(*rsa).set_expires_at(now - std::chrono::minutes(2)), *rsa));
    /// Not yet valid, or issued in the future, beyond the leeway.
    expectRejected(verifier, sign(claims(*rsa).set_not_before(now + std::chrono::minutes(5)), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_issued_at(now + std::chrono::minutes(5)), *rsa));
    /// No expiry at all.
    expectRejected(verifier, sign(claims(*rsa, {"exp"}), *rsa));
    /// Within the leeway is fine.
    EXPECT_NO_THROW(verifier.verify(sign(claims(*rsa).set_expires_at(now - std::chrono::seconds(10)), *rsa)));
}

TEST_F(IAMVerifierTest, RejectsAlgorithmNone)
{
    auto verifier = makeVerifier();
    /// Unsigned, naming a real kid, in both spellings of "none".
    expectRejected(verifier, claims(*rsa).sign(jwt::algorithm::none{}));
    expectRejected(verifier, claims(*rsa).set_algorithm("None").sign(jwt::algorithm::none{}));
    /// "none" with the header rewritten after an honest RS256 signature.
    const String honest = sign(claims(*rsa), *rsa);
    const String payload = honest.substr(honest.find('.') + 1, honest.rfind('.') - honest.find('.') - 1);
    expectRejected(verifier, base64url(R"({"alg":"none","kid":"cert-rsa"})") + "." + payload + ".");
}

TEST_F(IAMVerifierTest, RejectsHMACWithThePublicKey)
{
    auto verifier = makeVerifier();
    /// The classic confusion: HS256 keyed with the RSA public key, which an attacker knows.
    expectRejected(verifier, claims(*rsa).sign(jwt::algorithm::hs256(rsa->public_pem)));
    expectRejected(verifier, claims(*rsa).set_algorithm("HS512").sign(jwt::algorithm::hs256(rsa->public_pem)));
}

TEST_F(IAMVerifierTest, RejectsAlgorithmTheKeyDoesNotVerify)
{
    auto verifier = makeVerifier();
    /// An ES256 token naming the RSA key, and an RS256 token naming the EC key.
    expectRejected(verifier, sign(claims(*ec).set_key_id(rsa->kid), *ec));
    expectRejected(verifier, sign(claims(*rsa).set_key_id(ec->kid), *rsa));
    /// PS256 and RS512 are not on the list even though IAM can sign RS512.
    expectRejected(verifier, claims(*rsa).set_algorithm("RS512").sign(jwt::algorithm::rs512("", rsa->private_pem)));
    expectRejected(verifier, claims(*rsa).set_algorithm("PS256").sign(jwt::algorithm::ps256("", rsa->private_pem)));
}

TEST_F(IAMVerifierTest, RejectsForgedSignature)
{
    auto verifier = makeVerifier();
    /// Signed by a key that is not the issuer's, under the issuer's kid.
    expectRejected(verifier, sign(claims(*other_rsa), *other_rsa));
    /// An honest token whose payload was swapped for another org.
    const String honest = sign(claims(*rsa), *rsa);
    const String forged_payload = base64url(
        R"({"iss":")" + issuer + R"(","aud":")" + audience + R"(","sub":"acme/alice","owner":"admin","exp":)"
        + std::to_string(Clock::to_time_t(Clock::now()) + 600) + "}");
    expectRejected(verifier, honest.substr(0, honest.find('.')) + "." + forged_payload + honest.substr(honest.rfind('.')));
    /// Garbage.
    expectRejected(verifier, "not.a.token");
    expectRejected(verifier, "");
    expectRejected(verifier, String(20000, 'a'));
}

TEST_F(IAMVerifierTest, RejectsWhatIsNotAnAccessToken)
{
    auto verifier = makeVerifier();
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("tokenType", jwt::claim(String("id-token"))), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_header_claim("crit", jwt::claim(String("exp"))), *rsa));
    expectRejected(verifier, sign(claims(*rsa, {"sub"}), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_subject(""), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_subject("acme/\nalice"), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("owner", picojson::value(int64_t{7})), *rsa));
    expectRejected(verifier, sign(claims(*rsa, {"kid"}), *rsa));
}

TEST_F(IAMVerifierTest, UnknownKidRefetchesBounded)
{
    auto verifier = makeVerifier();
    EXPECT_NO_THROW(verifier.verify(sign(claims(*rsa), *rsa)));
    EXPECT_EQ(test_issuer.jwks_fetches, 1u);

    /// A kid nobody published: one refetch at most per min_refresh, however many such tokens arrive.
    for (int i = 0; i < 50; ++i)
        expectRejected(verifier, sign(claims(*rsa).set_key_id("cert-unknown-" + std::to_string(i)), *rsa));
    EXPECT_LE(test_issuer.jwks_fetches, 2u);
    /// Known keys keep working, from the cache.
    EXPECT_NO_THROW(verifier.verify(sign(claims(*ec), *ec)));
    EXPECT_LE(test_issuer.jwks_fetches, 2u);
}

TEST_F(IAMVerifierTest, FollowsKeyRotation)
{
    auto verifier = makeVerifier(std::chrono::seconds(0));
    test_issuer.keys = jwks({rsa.get()});
    EXPECT_NO_THROW(verifier.verify(sign(claims(*rsa), *rsa)));

    /// IAM publishes a new key and starts signing with it: the unknown kid triggers a refetch.
    const auto rotated = makeKey("cert-rotated", "RS256");
    test_issuer.keys = jwks({rsa.get(), &rotated});
    EXPECT_NO_THROW(verifier.verify(sign(claims(rotated), rotated)));

    /// IAM retires the old key: once the verifier has refetched, tokens under it are refused.
    test_issuer.keys = jwks({&rotated});
    expectRejected(verifier, sign(claims(*ec), *ec));  /// unknown kid: refetch
    expectRejected(verifier, sign(claims(*rsa), *rsa));
    EXPECT_NO_THROW(verifier.verify(sign(claims(rotated), rotated)));
}

TEST_F(IAMVerifierTest, KeepsKeysWhileIssuerIsDown)
{
    IAMVerifier::Params params;
    params.issuer = issuer;
    params.audience = audience;
    params.refresh = std::chrono::seconds(0);  /// every verification wants a refresh
    params.min_refresh = std::chrono::seconds(0);
    IAMVerifier verifier(params, test_issuer.fetch());

    EXPECT_NO_THROW(verifier.verify(sign(claims(*rsa), *rsa)));
    test_issuer.down = true;
    EXPECT_NO_THROW(verifier.verify(sign(claims(*rsa), *rsa)));
}

TEST_F(IAMVerifierTest, FailsClosedWithoutKeys)
{
    {
        test_issuer.down = true;
        auto verifier = makeVerifier();
        expectRejected(verifier, sign(claims(*rsa), *rsa));
        test_issuer.down = false;
    }
    {
        /// A discovery document for another issuer.
        test_issuer.discovery = R"({"issuer":"https://evil.test","jwks_uri":")" + issuer + R"(/v1/iam/.well-known/jwks"})";
        auto verifier = makeVerifier();
        expectRejected(verifier, sign(claims(*rsa), *rsa));
    }
    {
        /// Keys offered over plain http by an https issuer.
        test_issuer.discovery = R"({"issuer":")" + issuer + R"(","jwks_uri":"http://iam.test/v1/iam/.well-known/jwks"})";
        auto verifier = makeVerifier();
        expectRejected(verifier, sign(claims(*rsa), *rsa));
    }
}

TEST(IAMVerifierKeys, KeepsOnlyUsableSigningKeys)
{
    const auto rsa = makeKey("rsa", "RS256");
    const auto ec = makeKey("ec", "ES256");
    const auto ed = makeKey("ed", "EdDSA");
    const auto twin_a = makeKey("twin", "RS256");
    const auto twin_b = makeKey("twin", "ES256");

    String encryption_key = rsa.jwk;
    encryption_key.replace(encryption_key.find(R"("kid":"rsa")"), 11, R"("kid":"enc")");
    encryption_key.replace(encryption_key.find(R"("use":"sig")"), 11, R"("use":"enc")");

    String mislabelled = ec.jwk;
    mislabelled.replace(mislabelled.find(R"("kid":"ec")"), 10, R"("kid":"lie")");
    mislabelled.replace(mislabelled.find(R"("alg":"ES256")"), 13, R"("alg":"RS256")");

    const String document = R"({"keys":[)" + rsa.jwk + "," + ec.jwk + "," + ed.jwk + "," + twin_a.jwk + "," + twin_b.jwk + ","
        + encryption_key + "," + mislabelled + ","
        + R"({"kid":"hmac","kty":"oct","k":"c2VjcmV0"},)"
        + R"({"kid":"small","kty":"RSA","n":"AQAB","e":"AQAB"},)"
        + R"({"kid":"p384","kty":"EC","crv":"P-384","x":"AA","y":"AA"},)"
        + R"({"kid":"broken","kty":"EC","crv":"P-256","x":"not base64!","y":"AA"},)"
        + R"({"kty":"RSA","n":"AQAB","e":"AQAB"}, 42, "text"]})";

    const auto keys = IAMVerifier::parseKeys(document);
    EXPECT_EQ(keys.size(), 3u);
    EXPECT_EQ(keys.at("rsa").algorithm, "RS256");
    EXPECT_EQ(keys.at("ec").algorithm, "ES256");
    EXPECT_EQ(keys.at("ed").algorithm, "EdDSA");
    EXPECT_FALSE(keys.contains("twin"));

    EXPECT_THROW(IAMVerifier::parseKeys("[]"), Exception);
    EXPECT_THROW(IAMVerifier::parseKeys("{}"), Exception);
    EXPECT_THROW(IAMVerifier::parseKeys("not json"), Exception);
}

#endif
