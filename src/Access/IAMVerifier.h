#pragma once

#include <base/types.h>

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>


namespace DB
{

/// What a verified Hanzo IAM access token says about its bearer. The predicates are the ones
/// hanzoai/authz publishes (Claims.Home, Claims.Program, Claims.Machine) and are held to its
/// testdata/claims.json, which src/Access/tests/gtest_iam_verifier.cpp embeds.
///
/// `owner` is read for nothing: IAM stamps the org of the APPLICATION a token was minted through
/// into it, so a person would pick their tenant, and reach SuperAdmin, by picking an application.
struct IAMIdentity
{
    /// `sub`: `<org>/<name>` or an id for a person, `<appOwner>/<app>` for a program.
    String subject;
    /// The org the bearer acts in: the first entry of the signed `orgs` membership set, which IAM
    /// writes home-first from the user record. Empty when the set is absent or empty, or its first
    /// entry names no org: the bearer then acts in no org and a policy on currentOrg() shows it nothing.
    String org;
    /// `azp`: client id of the IAM application the token was issued to.
    String application;
    /// IAM signed `type: application`: a client_credentials (or workload) token, no person present.
    bool program = false;
    /// A human: not a program, and a non-empty membership set.
    bool person = false;
    /// SuperAdmin: a person whose home org is the reserved `admin`, in a token signed with the admin
    /// org's own key (Params::superadmin_kid). Never a program, never by membership elsewhere.
    bool superadmin = false;
    /// The `kid` of the key that verified the token.
    String kid;
    /// `exp`, seconds since the epoch.
    time_t expires_at = 0;
};

/// The identities one directory rule names (IAMAccessStorage, <rules>), and the role they get.
struct IAMRule
{
    enum class Kind : uint8_t
    {
        APPLICATION, /// a program whose token IAM minted for the application row `application`
        PERSON,      /// a person (IAMIdentity::person)
        SUPERADMIN,  /// SuperAdmin (IAMIdentity::superadmin)
    };

    Kind kind = Kind::PERSON;
    /// APPLICATION: the IAM application row, `<owner>/<name>` (e.g. `admin/hanzo-event`). A program
    /// matches when its `sub` is that row (IAM signs a machine token's `sub` as the row's id) and its
    /// `azp` is the row's `<name>` (HIP-0111: a client id is its row's name). The row is owner-scoped:
    /// only the platform creates rows in the reserved `admin` org, while a client id is first-come
    /// across every org, so a client id alone is anybody's to register.
    String application;
    String role;

    /// Whether `row` has the `<owner>/<name>` shape an APPLICATION rule names.
    static bool isApplicationRow(const String & row);

    bool matches(const IAMIdentity & identity) const;
};

/// Verifies Hanzo IAM access tokens (compact JWS) against the issuer's published keys.
///
/// Keys come from the issuer's OIDC discovery document (`<issuer>/.well-known/openid-configuration`
/// -> `jwks_uri`). They are cached, refetched once `Params::refresh` has passed, and refetched early
/// when a token names a `kid` the cache does not hold, but never more often than `Params::min_refresh`
/// after the previous attempt ended: a stream of forged kids cannot turn the server into a request
/// amplifier against the issuer. A key the cache holds keeps verifying while its set is refreshed:
/// one caller refreshes and every other caller uses the held set without waiting on the issuer. Only a
/// caller whose `kid` the cache does not hold waits for the fetch, since nothing else can verify it.
///
/// Algorithms: RS256, ES256 (P-256) and EdDSA (Ed25519), nothing else. The key decides the algorithm:
/// an RSA key verifies only RS256, a P-256 key only ES256, an Ed25519 key only EdDSA, and the token
/// header has to agree with the key its `kid` names. `none`, HS*, and every other value is refused
/// before a key is looked up, so no public key is ever used as an HMAC secret.
///
/// Claims: `iss` equals the issuer, `aud` contains the audience, `exp` is present and in the future,
/// `nbf` and `iat` are not in the future (each within `Params::leeway`), `sub` is present,
/// `tokenType`, when present, is `access-token` (an id_token is not a credential), and `orgs`, when
/// present, is an array of objects whose `org` and `role` are strings.
class IAMVerifier
{
public:
    struct Params
    {
        String issuer = "https://hanzo.id";
        String audience = "datastore";
        std::chrono::seconds leeway{60};
        std::chrono::seconds refresh{3600};
        std::chrono::seconds min_refresh{30};
        /// The admin org's signing key: SuperAdmin holds only for a token this key signed.
        String superadmin_kid = "cert-admin";
    };

    /// Returns the body of an HTTP GET of `url`; throws if the request fails or does not answer 200.
    using Fetch = std::function<String(const String & url)>;

    IAMVerifier(Params params_, Fetch fetch_);

    /// Throws Exception(AUTHENTICATION_FAILED) naming the reason if `token` is not a valid access token.
    IAMIdentity verify(const String & token) const;

    const Params & getParams() const { return params; }

    /// A public key from the issuer's JWKS, in PEM, and the one algorithm it verifies.
    struct Key
    {
        String algorithm;
        String pem;
    };
    using Keys = std::map<String, Key>;

    /// Parses a JWKS document into kid -> key. Keys this verifier cannot use are left out: a `use`
    /// other than `sig`, an `alg` that disagrees with the key type, an unsupported key type or curve,
    /// an RSA modulus under 2048 bits, and every kid that occurs more than once.
    static Keys parseKeys(const String & jwks);

private:
    std::shared_ptr<const Keys> findKeys(const String & kid) const;
    /// Called with fetch_mutex held.
    void refreshKeys() const;
    std::shared_ptr<const Keys> fetchKeys() const;

    const Params params;
    const Fetch fetch;

    using Clock = std::chrono::steady_clock;

    mutable std::mutex fetch_mutex;  /// one fetch at a time; the others wait and reuse its result
    mutable std::mutex mutex;        /// guards the fields below
    mutable std::shared_ptr<const Keys> keys;
    mutable Clock::time_point fetched_at;    /// end of the last successful fetch
    mutable Clock::time_point attempted_at;  /// end of the last fetch attempt, successful or not
    mutable bool attempted = false;
};

}
