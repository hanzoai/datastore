#include "config.h"

#if USE_JWT_CPP && USE_SSL

#include <Access/IAMVerifier.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>

#include <jwt-cpp/jwt.h>

#include <optional>
#include <set>
#include <string_view>


namespace DB
{

namespace ErrorCodes
{
    extern const int AUTHENTICATION_FAILED;
}

namespace
{

/// An IAM access token is a few hundred bytes to a few kilobytes; anything larger is not one.
constexpr size_t max_token_size = 16 * 1024;
/// Bound on every claim that becomes a name (user, organization, application).
constexpr size_t max_name_size = 256;
/// An RSA modulus under 2048 bits is not a key we verify with (NIST SP 800-131A).
constexpr size_t min_rsa_modulus_bytes = 256;

using Json = jwt::traits::kazuho_picojson;
using Decoded = jwt::decoded_jwt<Json>;

/// DER SubjectPublicKeyInfo prefixes (RFC 5480, RFC 8410): the fixed bytes that precede the raw
/// public key for id-ecPublicKey on prime256v1, and for id-Ed25519. They hold NUL bytes, hence the
/// explicit lengths: a literal read up to its first NUL would cut them short.
constexpr std::string_view p256_spki_prefix{
    "\x30\x59\x30\x13\x06\x07\x2a\x86\x48\xce\x3d\x02\x01\x06\x08\x2a\x86\x48\xce\x3d\x03\x01\x07\x03\x42\x00\x04", 27};
constexpr std::string_view ed25519_spki_prefix{"\x30\x2a\x30\x05\x06\x03\x2b\x65\x70\x03\x21\x00", 12};

/// Quotes a value taken from a token or a key document into an error message: bounded, printable.
String quote(std::string_view value)
{
    String out;
    for (char c : value.substr(0, 64))
        out += (c >= 0x20 && c < 0x7f) ? c : '?';
    if (value.size() > 64)
        out += "...";
    return out;
}

bool isName(const String & value)
{
    if (value.empty() || value.size() > max_name_size)
        return false;
    for (unsigned char c : value)
        if (c < 0x20 || c == 0x7f)
            return false;
    return true;
}

String decodeBase64Url(const String & value)
{
    return jwt::base::decode<jwt::alphabet::base64url>(jwt::base::pad<jwt::alphabet::base64url>(value));
}

String pemFromSPKI(const String & der)
{
    const String base64 = jwt::base::encode<jwt::alphabet::base64>(der);
    String pem = "-----BEGIN PUBLIC KEY-----\n";
    for (size_t pos = 0; pos < base64.size(); pos += 64)
        pem += base64.substr(pos, 64) + "\n";
    pem += "-----END PUBLIC KEY-----\n";
    return pem;
}

/// Loads `key` the way `verify` will, so a key OpenSSL refuses (e.g. an EC point off the curve) is
/// dropped when the document is read instead of failing every token that names it.
void checkLoads(const IAMVerifier::Key & key)
{
    if (key.algorithm == "RS256")
        jwt::algorithm::rs256{key.pem};
    else if (key.algorithm == "ES256")
        jwt::algorithm::es256{key.pem};
    else
        jwt::algorithm::ed25519{key.pem};
}

/// The key a JWK describes, and the one algorithm it verifies; nullopt when it is not one we use.
std::optional<IAMVerifier::Key> makeKey(const picojson::object & jwk)
{
    /// A member that is present must be a string; a key with a malformed member is dropped whole.
    bool malformed = false;
    auto text = [&](const char * name)
    {
        auto it = jwk.find(name);
        if (it == jwk.end())
            return String{};
        if (!it->second.is<std::string>())
        {
            malformed = true;
            return String{};
        }
        return it->second.get<std::string>();
    };

    const String kty = text("kty");
    const String use = text("use");
    const String alg = text("alg");
    const String crv = text("crv");
    if (malformed || (!use.empty() && use != "sig"))
        return {};

    IAMVerifier::Key key;
    if (kty == "RSA")
    {
        if (!alg.empty() && alg != "RS256")
            return {};
        const String n = text("n");
        const String e = text("e");
        if (malformed || n.empty() || e.empty())
            return {};
        String modulus = decodeBase64Url(n);
        modulus.erase(0, modulus.find_first_not_of('\0'));
        if (modulus.size() < min_rsa_modulus_bytes)
            return {};
        std::error_code ec;
        key = {"RS256", jwt::helper::create_public_key_from_rsa_components(n, e, ec)};
        if (ec)
            return {};
    }
    else if (kty == "EC")
    {
        if (crv != "P-256" || (!alg.empty() && alg != "ES256"))
            return {};
        const String x = decodeBase64Url(text("x"));
        const String y = decodeBase64Url(text("y"));
        if (malformed || x.size() != 32 || y.size() != 32)
            return {};
        key = {"ES256", pemFromSPKI(String(p256_spki_prefix) + x + y)};
    }
    else if (kty == "OKP")
    {
        if (crv != "Ed25519" || (!alg.empty() && alg != "EdDSA"))
            return {};
        const String x = decodeBase64Url(text("x"));
        if (malformed || x.size() != 32)
            return {};
        key = {"EdDSA", pemFromSPKI(String(ed25519_spki_prefix) + x)};
    }
    else
        return {};

    checkLoads(key);
    return key;
}

picojson::object parseObject(const String & document, std::string_view what)
{
    picojson::value value;
    const String error = picojson::parse(value, document);
    if (!error.empty() || !value.is<picojson::object>())
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM {} is not a JSON object", what);
    return value.get<picojson::object>();
}

/// The payload claim `name` as a string: nullopt when absent, an exception when present but not a string.
std::optional<String> stringClaim(const Decoded & token, const char * name)
{
    if (!token.has_payload_claim(name))
        return {};
    const auto claim = token.get_payload_claim(name);
    if (claim.get_type() != jwt::json::type::string)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token claim '{}' is not a string", name);
    return claim.as_string();
}

}


IAMVerifier::IAMVerifier(Params params_, Fetch fetch_)
    : params(std::move(params_)), fetch(std::move(fetch_))
{
}


IAMVerifier::Keys IAMVerifier::parseKeys(const String & jwks)
{
    const auto document = parseObject(jwks, "JWKS");
    const auto it = document.find("keys");
    if (it == document.end() || !it->second.is<picojson::array>())
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM JWKS has no 'keys' array");

    Keys keys;
    std::set<String> repeated;
    for (const auto & entry : it->second.get<picojson::array>())
    {
        if (!entry.is<picojson::object>())
            continue;
        const auto & jwk = entry.get<picojson::object>();
        const auto kid = jwk.find("kid");
        if (kid == jwk.end() || !kid->second.is<std::string>() || kid->second.get<std::string>().empty())
            continue;

        std::optional<Key> key;
        try
        {
            key = makeKey(jwk);
        }
        catch (const std::exception &)
        {
            /// Undecodable base64 or a key OpenSSL refuses: not a key we verify with.
        }
        if (!key)
            continue;

        if (!keys.emplace(kid->second.get<std::string>(), std::move(*key)).second)
            repeated.insert(kid->second.get<std::string>());
    }

    /// A kid that names two keys names neither.
    for (const auto & kid : repeated)
        keys.erase(kid);
    return keys;
}


std::shared_ptr<const IAMVerifier::Keys> IAMVerifier::fetchKeys() const
{
    String issuer = params.issuer;
    while (issuer.ends_with('/'))
        issuer.pop_back();
    const auto discovery = parseObject(fetch(issuer + "/.well-known/openid-configuration"), "discovery document");

    /// OpenID Connect Discovery 1.0, section 4.3: the document must name the issuer it was fetched for.
    const auto discovered_issuer = discovery.find("issuer");
    if (discovered_issuer == discovery.end() || !discovered_issuer->second.is<std::string>()
        || discovered_issuer->second.get<std::string>() != params.issuer)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM discovery document does not name issuer {}", params.issuer);

    const auto jwks_uri = discovery.find("jwks_uri");
    if (jwks_uri == discovery.end() || !jwks_uri->second.is<std::string>())
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM discovery document has no jwks_uri");
    const String & uri = jwks_uri->second.get<std::string>();

    /// Keys are trusted only over TLS, unless the operator configured a plain-HTTP issuer and so
    /// already trusts the network between this server and IAM.
    if (!uri.starts_with("https://") && !(params.issuer.starts_with("http://") && uri.starts_with("http://")))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM jwks_uri {} is not https", quote(uri));

    auto fresh = std::make_shared<const Keys>(parseKeys(fetch(uri)));
    if (fresh->empty())
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM JWKS at {} holds no RS256, ES256 or EdDSA signing key", quote(uri));
    return fresh;
}


void IAMVerifier::refreshKeys() const
{
    {
        std::lock_guard lock(mutex);
        /// Bounded: an attempt that ended less than min_refresh ago stands, including the one another
        /// caller finished while this one waited for fetch_mutex.
        if (attempted && Clock::now() - attempted_at < params.min_refresh)
            return;
    }

    /// The attempt is stamped when it ends, not when it starts: a fetch slower than min_refresh would
    /// otherwise hand every caller queued behind it a bound that had already run out, and each would
    /// fetch again in turn.
    std::shared_ptr<const Keys> fresh;
    try
    {
        fresh = fetchKeys();
    }
    catch (...)
    {
        std::lock_guard lock(mutex);
        attempted = true;
        attempted_at = Clock::now();
        throw;
    }

    std::lock_guard lock(mutex);
    keys = std::move(fresh);
    attempted = true;
    attempted_at = fetched_at = Clock::now();
}


std::shared_ptr<const IAMVerifier::Keys> IAMVerifier::findKeys(const String & kid) const
{
    bool held = false;
    {
        std::lock_guard lock(mutex);
        held = keys && keys->contains(kid);
        if (held && Clock::now() - fetched_at < params.refresh)
            return keys;
    }

    /// Stale, never fetched, or the kid is new (IAM rotated its keys): refetch, within the bound. A
    /// held key stays in service meanwhile: when another caller is already fetching, this one verifies
    /// with the set it has instead of waiting on the issuer, which may be slow or down. A kid the set
    /// does not hold has nothing to verify with, so that caller waits for the fetch.
    std::unique_lock fetch_lock(fetch_mutex, std::defer_lock);
    if (held && !fetch_lock.try_lock())
    {
        std::lock_guard lock(mutex);
        return keys;
    }
    if (!fetch_lock.owns_lock())
        fetch_lock.lock();

    try
    {
        refreshKeys();
    }
    catch (const Exception &)
    {
        std::lock_guard lock(mutex);
        if (!keys)
            throw;
        /// The issuer is unreachable or answered nonsense; the keys already held stay in service.
        tryLogCurrentException(getLogger("IAMVerifier"), "Cannot refresh IAM keys, keeping the previous set", LogsLevel::warning);
    }
    catch (const std::exception & e)
    {
        std::lock_guard lock(mutex);
        if (!keys)
            throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "Cannot fetch IAM keys: {}", e.what());
        LOG_WARNING(getLogger("IAMVerifier"), "Cannot refresh IAM keys, keeping the previous set: {}", e.what());
    }

    std::lock_guard lock(mutex);
    return keys ? keys : std::make_shared<const Keys>();
}


IAMIdentity IAMVerifier::verify(const String & token) const
{
    if (token.empty() || token.size() > max_token_size)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token is empty or larger than {} bytes", max_token_size);

    std::optional<Decoded> decoded;
    try
    {
        decoded.emplace(token);
    }
    catch (const std::exception &)
    {
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token is not a compact JWS");
    }

    /// RFC 7515, section 4.1.11: an extension we do not understand, marked critical, must be refused.
    if (decoded->has_header_claim("crit"))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token carries a critical header extension");

    String algorithm;
    String kid;
    try
    {
        algorithm = decoded->get_algorithm();
        kid = decoded->get_key_id();
    }
    catch (const std::exception &)
    {
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token header has no string 'alg' and 'kid'");
    }

    if (algorithm != "RS256" && algorithm != "ES256" && algorithm != "EdDSA")
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token algorithm '{}' is not accepted", quote(algorithm));

    const auto current = findKeys(kid);
    const auto key = current->find(kid);
    if (key == current->end())
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token is signed with unknown key '{}'", quote(kid));
    if (key->second.algorithm != algorithm)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED,
            "IAM token algorithm '{}' does not match key '{}', which verifies {}", quote(algorithm), quote(kid), key->second.algorithm);

    const auto leeway = static_cast<size_t>(params.leeway.count());
    auto verifier = jwt::verify()
        .with_issuer(params.issuer)
        .with_audience(params.audience)
        .leeway(leeway)
        .expires_at_leeway(leeway);  /// unlike the default check, this one fails a token with no `exp`

    std::error_code ec;
    try
    {
        if (algorithm == "RS256")
            verifier.allow_algorithm(jwt::algorithm::rs256{key->second.pem});
        else if (algorithm == "ES256")
            verifier.allow_algorithm(jwt::algorithm::es256{key->second.pem});
        else
            verifier.allow_algorithm(jwt::algorithm::ed25519{key->second.pem});

        verifier.verify(*decoded, ec);
    }
    catch (const std::exception &)
    {
        /// E.g. an `iat` or `nbf` that is not an integer.
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token claims are malformed");
    }
    if (ec)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token rejected: {}", ec.message());

    /// The signature and the registered claims hold; what remains is what the token says about its bearer.
    if (const auto token_type = stringClaim(*decoded, "tokenType"); token_type && *token_type != "access-token")
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token is a '{}', not an access token", quote(*token_type));

    IAMIdentity identity;
    identity.kid = kid;
    identity.subject = stringClaim(*decoded, "sub").value_or("");
    if (!isName(identity.subject))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token 'sub' is missing, empty, too long or not printable");

    identity.application = stringClaim(*decoded, "azp").value_or("");
    if (!identity.application.empty() && !isName(identity.application))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token 'azp' is too long or not printable");

    identity.program = stringClaim(*decoded, "type").value_or("") == "application";

    /// The membership set, home org first. Its shape is authz.Membership: a token IAM did not sign
    /// in that shape is refused, never read around.
    size_t memberships = 0;
    if (decoded->has_payload_claim("orgs"))
    {
        const auto orgs = decoded->get_payload_claim("orgs");
        if (orgs.get_type() != jwt::json::type::array)
            throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token claim 'orgs' is not an array");
        const auto entries = orgs.as_array();
        for (const auto & entry : entries)
        {
            if (!entry.is<picojson::object>())
                throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token claim 'orgs' holds a non-object");
            for (const auto * field : {"org", "role"})
            {
                const auto & membership = entry.get<picojson::object>();
                const auto it = membership.find(field);
                if (it != membership.end() && !it->second.is<std::string>())
                    throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token membership '{}' is not a string", field);
            }
        }
        memberships = entries.size();
        if (memberships > 0)
        {
            const auto & home = entries.front().get<picojson::object>();
            if (const auto it = home.find("org"); it != home.end())
                identity.org = it->second.get<std::string>();
        }
    }
    if (!identity.org.empty() && !isName(identity.org))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "IAM token home org is too long or not printable");

    identity.person = !identity.program && memberships > 0;
    identity.superadmin = identity.person && identity.org == "admin" && identity.kid == params.superadmin_kid;
    identity.expires_at = std::chrono::system_clock::to_time_t(decoded->get_expires_at());
    return identity;
}


bool IAMRule::isApplicationRow(const String & row)
{
    const auto slash = row.find('/');
    return slash != String::npos && slash > 0 && slash + 1 < row.size() && row.find('/', slash + 1) == String::npos && isName(row);
}


bool IAMRule::matches(const IAMIdentity & identity) const
{
    switch (kind)
    {
        case Kind::APPLICATION:
        {
            /// Both halves: the row IAM minted the token for (`sub`), and the client that holds it (`azp`),
            /// so neither a same-named client of another org nor a token delegated to another client matches.
            if (!identity.program || identity.subject != application)
                return false;
            const auto slash = application.find('/');
            return slash != String::npos && identity.application == std::string_view(application).substr(slash + 1);
        }
        case Kind::PERSON:
            return identity.person;
        case Kind::SUPERADMIN:
            return identity.superadmin;
    }
    return false;
}

}

#endif
