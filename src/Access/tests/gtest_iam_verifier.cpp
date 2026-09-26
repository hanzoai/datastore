#include "config.h"

#if USE_JWT_CPP && USE_SSL

#include <Access/IAMVerifier.h>
#include <Access/tests/IAMTestIssuer.h>
#include <Common/Exception.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <thread>
#include <vector>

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
        EXPECT_EQ(identity.org, "acme");  /// the home org from `orgs`, not `owner` ("hanzo")
        EXPECT_EQ(identity.application, "acme-console");
        EXPECT_FALSE(identity.program);
        EXPECT_TRUE(identity.person);
        EXPECT_FALSE(identity.superadmin);
        EXPECT_EQ(identity.kid, key->kid);
        EXPECT_GT(identity.expires_at, Clock::to_time_t(Clock::now()));
    }
    /// One discovery, one JWKS: the keys are cached.
    EXPECT_EQ(test_issuer.jwks_fetches, 1u);
}

TEST_F(IAMVerifierTest, ReadsProgramTokens)
{
    auto verifier = makeVerifier();
    const auto identity = verifier.verify(sign(
        claims(*rsa, {"orgs"}).set_subject("admin/cloud").set_payload_claim("type", jwt::claim(String("application")))
            .set_payload_claim("azp", jwt::claim(String("hanzo-cloud"))),
        *rsa));
    EXPECT_TRUE(identity.program);
    EXPECT_FALSE(identity.person);
    EXPECT_EQ(identity.application, "hanzo-cloud");
    /// A program's org is a membership IAM granted its application, never its `owner`.
    EXPECT_EQ(identity.org, "");
}

TEST_F(IAMVerifierTest, AcceptsAudienceArrayAndTokenWithoutOrg)
{
    auto verifier = makeVerifier();
    picojson::array audiences{picojson::value("console"), picojson::value(audience)};
    const auto identity = verifier.verify(sign(claims(*rsa, {"orgs"}).set_audience(audiences), *rsa));
    EXPECT_EQ(identity.org, "");
    EXPECT_FALSE(identity.person);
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
        R"({"iss":")" + issuer + R"(","aud":")" + audience + R"(","sub":"acme/alice","orgs":[{"org":"admin"}],"exp":)"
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
    /// A membership set in any shape but authz.Membership's is refused, not read around.
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("orgs", picojson::value(String("acme"))), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("orgs", picojson::value(picojson::array{picojson::value(String("acme"))})), *rsa));
    picojson::object numeric_org;
    numeric_org["org"] = picojson::value(int64_t{7});
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("orgs", picojson::value(picojson::array{picojson::value(numeric_org)})), *rsa));
    picojson::object numeric_role;
    numeric_role["org"] = picojson::value(String("acme"));
    numeric_role["role"] = picojson::value(true);
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("orgs", picojson::value(picojson::array{picojson::value(numeric_role)})), *rsa));
    expectRejected(verifier, sign(claims(*rsa).set_payload_claim("orgs", memberships({"acme\nzoo"})), *rsa));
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

/// hanzoai/authz testdata/claims.json, from the contrib/authz submodule: the claim predicates as data,
/// which authz's own TestClaimVectors reads too. Both suites hold their reader to the same cases.
constexpr char claim_vectors[] = {
#embed "../../../contrib/authz/testdata/claims.json"
};

TEST(IAMVerifierVectors, AgreeWithAuthz)
{
    picojson::value document;
    ASSERT_EQ(picojson::parse(document, String(claim_vectors, sizeof(claim_vectors))), "");
    const auto & vectors = document.get<picojson::object>();
    const String superadmin_kid = vectors.at("superadmin_kid").get<std::string>();
    const auto & cases = vectors.at("cases").get<picojson::array>();
    ASSERT_FALSE(cases.empty());

    /// One key per kid the vectors name, all published by one issuer.
    std::map<String, std::unique_ptr<TestKey>> keys;
    std::vector<const TestKey *> published;
    for (const auto & entry : cases)
    {
        const String kid = entry.get<picojson::object>().at("kid").get<std::string>();
        if (!keys.contains(kid))
        {
            keys[kid] = std::make_unique<TestKey>(makeKey(kid, "RS256"));
            published.push_back(keys[kid].get());
        }
    }

    TestIssuer test_issuer;
    test_issuer.keys = jwks(published);
    IAMVerifier::Params params;
    params.issuer = issuer;
    params.audience = audience;
    params.superadmin_kid = superadmin_kid;
    IAMVerifier verifier(params, test_issuer.fetch());

    for (const auto & entry : cases)
    {
        const auto & vector = entry.get<picojson::object>();
        const String name = vector.at("name").get<std::string>();
        const auto & key = *keys.at(vector.at("kid").get<std::string>());

        /// The vector's claims, inside an otherwise honest token: issuer, audience, lifetime.
        auto token = jwt::create()
            .set_key_id(key.kid)
            .set_issuer(issuer)
            .set_audience(audience)
            .set_issued_at(Clock::now())
            .set_expires_at(Clock::now() + std::chrono::minutes(10))
            .set_payload_claim("tokenType", jwt::claim(String("access-token")));
        for (const auto & [claim, value] : vector.at("claims").get<picojson::object>())
            token.set_payload_claim(claim, value);

        const auto identity = verifier.verify(sign(token, key));
        EXPECT_EQ(identity.org, vector.at("org").get<std::string>()) << name;
        EXPECT_EQ(identity.program, vector.at("program").get<bool>()) << name;
        EXPECT_EQ(identity.person, vector.at("person").get<bool>()) << name;
        EXPECT_EQ(identity.superadmin, vector.at("superadmin").get<bool>()) << name;
    }
}

TEST(IAMRules, ApplicationRuleNamesTheRowAndItsClient)
{
    const auto key = makeKey("cert-built-in", "RS256");
    TestIssuer test_issuer;
    test_issuer.keys = jwks({&key});
    IAMVerifier::Params params;
    params.issuer = issuer;
    params.audience = audience;
    IAMVerifier verifier(params, test_issuer.fetch());

    const IAMRule sink{IAMRule::Kind::APPLICATION, "admin/hanzo-event", "sink"};

    /// A machine token as IAM mints it: `sub` is the application row, `azp` its client id.
    auto program = [&](const String & subject, const String & client, const String & type = "application")
    {
        return verifier.verify(sign(
            claims(key, {"orgs"})
                .set_subject(subject)
                .set_payload_claim("azp", jwt::claim(client))
                .set_payload_claim("type", jwt::claim(type)),
            key));
    };

    /// The platform's row: the event app.
    EXPECT_TRUE(sink.matches(program("admin/hanzo-event", "hanzo-event")));

    /// A tenant that registered the client id `hanzo-event` first, under its own org: IAM signs its
    /// row as `sub`, which is the tenant's, whatever the client id, the membership or the key.
    auto squatter = sign(
        claims(key, {"orgs"})
            .set_subject("evilcorp/hanzo-event")
            .set_payload_claim("owner", jwt::claim(String("evilcorp")))
            .set_payload_claim("azp", jwt::claim(String("hanzo-event")))
            .set_payload_claim("type", jwt::claim(String("application")))
            .set_payload_claim("orgs", memberships({"evilcorp"})),
        key);
    EXPECT_FALSE(sink.matches(verifier.verify(squatter)));

    /// The row's token held by another client (delegated or exchanged), a person whose `sub` spells
    /// the row, and a `type` that is not IAM's word for a program.
    EXPECT_FALSE(sink.matches(program("admin/hanzo-event", "hanzo-sandbox")));
    EXPECT_FALSE(sink.matches(verifier.verify(sign(claims(key).set_subject("admin/hanzo-event")
        .set_payload_claim("azp", jwt::claim(String("hanzo-event"))), key))));
    EXPECT_FALSE(sink.matches(program("admin/hanzo-event", "hanzo-event", "program")));
    /// Another row of the platform is another program.
    EXPECT_FALSE(sink.matches(program("admin/hanzo-o11y", "hanzo-o11y")));

    /// A rule names a row, `<owner>/<name>`, and never a bare client id.
    EXPECT_TRUE(IAMRule::isApplicationRow("admin/hanzo-event"));
    for (const auto * bad : {"hanzo-event", "", "/hanzo-event", "admin/", "admin/hanzo/event", "admin/hanzo\nevent"})
        EXPECT_FALSE(IAMRule::isApplicationRow(bad)) << bad;
    EXPECT_FALSE(IAMRule::isApplicationRow(String("admin/hanzo") + '\x01' + "event"));
}

namespace
{

/// An issuer for the refresh tests: safe to call from many threads, and as slow or as down as the test
/// makes it. `attempts` counts discovery fetches, one per refresh attempt.
struct SlowIssuer
{
    String keys;
    std::chrono::milliseconds delay{0};
    std::atomic<bool> slow{false};
    std::atomic<bool> down{false};
    std::atomic<size_t> attempts{0};

    IAMVerifier::Fetch fetch()
    {
        return [this](const String & url) -> String
        {
            if (slow)
                std::this_thread::sleep_for(delay);
            if (down)
                throw std::runtime_error("timeout");
            if (url == issuer + "/.well-known/openid-configuration")
            {
                ++attempts;
                return R"({"issuer":")" + issuer + R"(","jwks_uri":")" + issuer + R"(/jwks"})";
            }
            return keys;
        };
    }
};

/// Seconds each of `callers` concurrent verify() calls of `token` took.
std::vector<double> verifyConcurrently(const IAMVerifier & verifier, const String & token, size_t callers, bool accepted)
{
    std::vector<double> seconds(callers);
    std::vector<std::thread> threads;
    for (size_t i = 0; i < callers; ++i)
        threads.emplace_back([&, i]
        {
            const auto start = std::chrono::steady_clock::now();
            if (accepted)
                EXPECT_NO_THROW(verifier.verify(token));
            else
                EXPECT_THROW(verifier.verify(token), Exception);
            seconds[i] = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        });
    for (auto & thread : threads)
        thread.join();
    std::sort(seconds.begin(), seconds.end());
    return seconds;
}

}

TEST(IAMVerifierRefresh, HeldKeyKeepsVerifyingWhileTheSetRefreshes)
{
    /// The hourly refresh falls due while the issuer is blackholed (every fetch hangs, then fails): one
    /// login pays for the attempt, every other login verifies with the key it already holds.
    const auto key = makeKey("cert-rsa", "RS256");
    SlowIssuer slow_issuer;
    slow_issuer.keys = jwks({&key});
    slow_issuer.delay = std::chrono::milliseconds(2000);
    IAMVerifier::Params params;
    params.issuer = issuer;
    params.audience = audience;
    params.refresh = std::chrono::seconds(1);      /// scaled down from 3600s
    params.min_refresh = std::chrono::seconds(1);  /// scaled down from 30s
    IAMVerifier verifier(params, slow_issuer.fetch());

    const String token = sign(claims(key), key);
    ASSERT_NO_THROW(verifier.verify(token));
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));  /// the held set is stale and a refresh is due
    slow_issuer.slow = true;
    slow_issuer.down = true;

    const auto seconds = verifyConcurrently(verifier, token, 8, /* accepted = */ true);
    EXPECT_EQ(slow_issuer.attempts, 1u);  /// the warm fetch; the failed one never reached discovery's answer
    EXPECT_GE(seconds.back(), 1.5);       /// the one refreshing caller
    EXPECT_LT(seconds[seconds.size() - 2], 0.5) << "a second caller waited on the issuer";
}

TEST(IAMVerifierRefresh, SlowFetchDoesNotLetWaitersRefetch)
{
    /// A burst of tokens naming a kid nobody published, against an issuer slower than min_refresh: the
    /// callers queued behind the one fetch reuse its outcome instead of each fetching again in turn.
    const auto key = makeKey("cert-rsa", "RS256");
    SlowIssuer slow_issuer;
    slow_issuer.keys = jwks({&key});
    slow_issuer.delay = std::chrono::milliseconds(800);  /// two requests per refresh: 1.6s per attempt
    IAMVerifier::Params params;
    params.issuer = issuer;
    params.audience = audience;
    params.min_refresh = std::chrono::seconds(1);
    IAMVerifier verifier(params, slow_issuer.fetch());

    ASSERT_NO_THROW(verifier.verify(sign(claims(key), key)));
    ASSERT_EQ(slow_issuer.attempts, 1u);
    std::this_thread::sleep_for(std::chrono::milliseconds(1100));  /// past min_refresh: one refetch is due
    slow_issuer.slow = true;

    verifyConcurrently(verifier, sign(claims(key).set_key_id("cert-unknown"), key), 8, /* accepted = */ false);
    EXPECT_EQ(slow_issuer.attempts, 2u);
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
