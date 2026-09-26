#include "config.h"

#if USE_JWT_CPP && USE_SSL

#include <Access/IAMAccessStorage.h>
#include <Access/AccessChangesNotifier.h>
#include <Access/AccessControl.h>
#include <Access/Credentials.h>
#include <Access/Role.h>
#include <Access/User.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <Common/typeid_cast.h>

#include <Poco/JSON/Array.h>
#include <Poco/JSON/Object.h>
#include <Poco/JSON/Stringifier.h>
#include <Poco/Net/Context.h>
#include <Poco/Net/HTTPClientSession.h>
#include <Poco/Net/HTTPRequest.h>
#include <Poco/Net/HTTPResponse.h>
#include <Poco/Net/HTTPSClientSession.h>
#include <Poco/URI.h>
#include <Poco/Util/AbstractConfiguration.h>

#include <openssl/ssl.h>

#include <algorithm>
#include <sstream>


namespace DB
{

namespace ErrorCodes
{
    extern const int AUTHENTICATION_FAILED;
    extern const int BAD_ARGUMENTS;
}

namespace
{

/// A discovery document or a JWKS is a few kilobytes.
constexpr size_t max_document_size = 1024 * 1024;
constexpr Poco::Timespan::TimeDiff fetch_timeout_seconds = 5;

/// GET `url` from the issuer. Over https the certificate chain is verified by OpenSSL itself (not by the
/// server-wide <openSSL><client> handler, which a deployment may have set to accept anything) and the host
/// name is checked against the certificate: whoever answers here decides which tokens are genuine.
String fetchFromIssuer(const String & url)
{
    const Poco::URI uri(url);
    std::unique_ptr<Poco::Net::HTTPClientSession> session;
    if (uri.getScheme() == "https")
    {
        Poco::Net::Context::Params tls;
        tls.verificationMode = Poco::Net::Context::VERIFY_STRICT;
        tls.loadDefaultCAs = true;
        Poco::Net::Context::Ptr context = new Poco::Net::Context(Poco::Net::Context::TLSV1_2_CLIENT_USE, tls);
        SSL_CTX_set_verify(context->sslContext(), SSL_VERIFY_PEER, nullptr);
        context->enableExtendedCertificateVerification(true);
        session = std::make_unique<Poco::Net::HTTPSClientSession>(uri.getHost(), uri.getPort(), context);
    }
    else if (uri.getScheme() == "http")
        session = std::make_unique<Poco::Net::HTTPClientSession>(uri.getHost(), uri.getPort());
    else
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM URL {} is neither http nor https", url);

    const Poco::Timespan timeout(fetch_timeout_seconds, 0);
    session->setTimeout(timeout, timeout, timeout);

    Poco::Net::HTTPRequest request(Poco::Net::HTTPRequest::HTTP_GET, uri.getPathAndQuery(), Poco::Net::HTTPMessage::HTTP_1_1);
    request.set("Accept", "application/json");
    session->sendRequest(request);

    Poco::Net::HTTPResponse response;
    auto & body = session->receiveResponse(response);
    if (response.getStatus() != Poco::Net::HTTPResponse::HTTP_OK)
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "GET {} answered {}", url, static_cast<int>(response.getStatus()));

    String document;
    char buffer[4096];
    while (body.read(buffer, sizeof(buffer)) || body.gcount() > 0)
    {
        document.append(buffer, static_cast<size_t>(body.gcount()));
        if (document.size() > max_document_size)
            throw Exception(ErrorCodes::AUTHENTICATION_FAILED, "GET {} answered more than {} bytes", url, max_document_size);
    }
    return document;
}

IAMVerifier::Params parseParams(const Poco::Util::AbstractConfiguration & config, const String & prefix)
{
    IAMVerifier::Params params;
    params.issuer = config.getString(prefix + ".issuer", params.issuer);
    params.audience = config.getString(prefix + ".audience", params.audience);
    params.superadmin_kid = config.getString(prefix + ".superadmin_kid", params.superadmin_kid);

    const Poco::URI issuer(params.issuer);
    if ((issuer.getScheme() != "https" && issuer.getScheme() != "http") || issuer.getHost().empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: 'issuer' must be an absolute URL, got '{}'", params.issuer);
    if (params.audience.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: 'audience' is empty");
    if (params.superadmin_kid.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: 'superadmin_kid' is empty");
    return params;
}

/// The element names under `<prefix>.<list>`, e.g. <roles><tenant/></roles>.
Strings parseNames(const Poco::Util::AbstractConfiguration & config, const String & prefix, const String & list)
{
    Strings names;
    if (config.has(prefix + "." + list))
        config.keys(prefix + "." + list, names);
    return names;
}

std::vector<IAMAccessStorage::Rule> parseRules(const Poco::Util::AbstractConfiguration & config, const String & prefix)
{
    using Kind = IAMAccessStorage::Rule::Kind;
    std::vector<IAMAccessStorage::Rule> rules;
    if (!config.has(prefix + ".rules"))
        return rules;

    Poco::Util::AbstractConfiguration::Keys keys;
    config.keys(prefix + ".rules", keys);
    for (const auto & key : keys)
    {
        const String rule_prefix = prefix + ".rules." + key;
        if (key != "rule" && !key.starts_with("rule["))
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: unexpected <{}> in <rules>, only <rule> is allowed", key);

        IAMAccessStorage::Rule rule{};
        size_t matchers = 0;
        Poco::Util::AbstractConfiguration::Keys fields;
        config.keys(rule_prefix, fields);
        for (const auto & field : fields)
        {
            if (field == "application")
            {
                rule.kind = Kind::APPLICATION;
                rule.application = config.getString(rule_prefix + ".application");
                if (!IAMRule::isApplicationRow(rule.application))
                    throw Exception(ErrorCodes::BAD_ARGUMENTS,
                        "IAM user directory: {} must name an IAM application row as <owner>/<name>, got '{}'",
                        rule_prefix, rule.application);
                ++matchers;
            }
            else if (field == "person")
            {
                rule.kind = Kind::PERSON;
                ++matchers;
            }
            else if (field == "superadmin")
            {
                rule.kind = Kind::SUPERADMIN;
                ++matchers;
            }
            else if (field == "role")
                rule.role = config.getString(rule_prefix + ".role");
            else
                throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: unexpected <{}> in {}", field, rule_prefix);
        }

        if (matchers != 1)
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "IAM user directory: {} must have exactly one of <application>, <person/>, <superadmin/>", rule_prefix);
        if (rule.role.empty())
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "IAM user directory: {} has no <role>", rule_prefix);
        rules.push_back(std::move(rule));
    }
    return rules;
}

}


IAMAccessStorage::IAMAccessStorage(
    const String & storage_name_,
    AccessControl & access_control_,
    const Poco::Util::AbstractConfiguration & config,
    const String & prefix,
    IAMVerifier::Fetch fetch)
    : IAccessStorage(storage_name_)
    , access_control(access_control_)
    , verifier(parseParams(config, prefix), fetch ? std::move(fetch) : IAMVerifier::Fetch{fetchFromIssuer})
    , common_roles(parseNames(config, prefix, "roles"))
    , grantees(parseNames(config, prefix, "grantees"))
    , rules(parseRules(config, prefix))
    , memory_storage(storage_name_, access_control.getChangesNotifier(), false)
{
    role_change_subscription = access_control.subscribeForChanges<Role>(
        [this](const std::vector<AccessChangesNotifier::Change> & changes)
        {
            /// Called on every notification round, with nothing when no role changed.
            if (!changes.empty())
                refreshGrantees();
        });
}


RolesOrUsersSet IAMAccessStorage::resolveGrantees() const
{
    RolesOrUsersSet resolved;
    for (const auto & name : grantees)
        if (const auto role = access_control.find<Role>(name))
            resolved.add(*role);
    return resolved;
}


void IAMAccessStorage::refreshGrantees()
{
    /// Resolved before taking `mutex`: AccessControl::find() asks this storage too.
    const auto resolved = resolveGrantees();

    std::lock_guard lock(mutex);
    for (const auto & id : memory_storage.findAll<User>())
    {
        const auto user = memory_storage.tryRead<User>(id);
        if (!user || user->grantees.all || user->grantees == resolved)
            continue;
        memory_storage.update(id, [&](const AccessEntityPtr & entity, const UUID &) -> AccessEntityPtr
        {
            auto changed = typeid_cast<std::shared_ptr<User>>(entity->clone());
            changed->grantees = resolved;
            return changed;
        });
    }
}


String IAMAccessStorage::getStorageParamsJSON() const
{
    Poco::JSON::Object json;
    json.set("issuer", verifier.getParams().issuer);
    json.set("audience", verifier.getParams().audience);
    json.set("superadmin_kid", verifier.getParams().superadmin_kid);

    Poco::JSON::Array roles_json;
    for (const auto & role : common_roles)
        roles_json.add(role);
    json.set("roles", roles_json);

    Poco::JSON::Array grantees_json;
    for (const auto & role : grantees)
        grantees_json.add(role);
    json.set("grantees", grantees_json);

    Poco::JSON::Array rules_json;
    for (const auto & rule : rules)
    {
        Poco::JSON::Object rule_json;
        switch (rule.kind)
        {
            case Rule::Kind::APPLICATION: rule_json.set("application", rule.application); break;
            case Rule::Kind::PERSON: rule_json.set("person", true); break;
            case Rule::Kind::SUPERADMIN: rule_json.set("superadmin", true); break;
        }
        rule_json.set("role", rule.role);
        rules_json.add(rule_json);
    }
    json.set("rules", rules_json);

    std::ostringstream out; // STYLE_CHECK_ALLOW_STD_STRING_STREAM
    out.exceptions(std::ios::failbit);
    Poco::JSON::Stringifier::stringify(json, out);
    return out.str();
}


Strings IAMAccessStorage::getRoleNames(const IAMIdentity & identity) const
{
    Strings names = common_roles;
    for (const auto & rule : rules)
        if (rule.matches(identity) && std::find(names.begin(), names.end(), rule.role) == names.end())
            names.push_back(rule.role);
    return names;
}


std::optional<AuthResult> IAMAccessStorage::authenticateImpl(
    const Credentials & credentials,
    const Poco::Net::IPAddress & address,
    const ExternalAuthenticators & /* external_authenticators */,
    const ClientInfo & /* client_info */,
    bool throw_if_user_not_exists,
    bool /* allow_no_password */,
    bool /* allow_plaintext_password */) const
{
    /// Only a token authenticates here; a name and a password belong to the other directories.
    const auto * jwt_credentials = typeid_cast<const JWTCredentials *>(&credentials);
    if (!jwt_credentials)
    {
        if (throw_if_user_not_exists)
            throwNotFound(AccessEntityType::USER, credentials.getUserName(), getStorageName());
        return std::nullopt;
    }

    const IAMIdentity identity = verifier.verify(jwt_credentials->getToken());

    /// The user is named by the token. If another directory already holds that name, every by-name
    /// lookup (grants, quotas, currentUser()) would be ambiguous between the two, so the token is refused.
    if (const auto other = access_control.find<User>(identity.subject); other && !exists(*other))
        throw Exception(ErrorCodes::AUTHENTICATION_FAILED,
            "IAM subject '{}' is already a user of another user directory", identity.subject);

    /// Resolved before taking `mutex`: AccessControl::find() asks this storage too.
    std::vector<UUID> roles;
    for (const auto & name : getRoleNames(identity))
    {
        if (const auto role = access_control.find<Role>(name))
            roles.push_back(*role);
        else
            LOG_WARNING(getLogger(), "Role '{}' of IAM subject '{}' does not exist, so it is not granted", name, identity.subject);
    }

    /// Whom a GRANT made under this identity may name. InterpreterGrantQuery checks the user's grantees,
    /// not the session's, so they are kept on the user and follow the subject's latest token. Only
    /// SuperAdmin names anyone; everyone else names the configured roles that exist (refreshGrantees
    /// adds one created later).
    const RolesOrUsersSet allowed_grantees = identity.superadmin ? RolesOrUsersSet{RolesOrUsersSet::AllTag{}} : resolveGrantees();

    UUID id;
    {
        std::lock_guard lock(mutex);
        if (const auto found = memory_storage.find<User>(identity.subject))
        {
            id = *found;
            if (memory_storage.read<User>(id)->grantees != allowed_grantees)
            {
                memory_storage.update(id, [&](const AccessEntityPtr & entity, const UUID &) -> AccessEntityPtr
                {
                    auto user = typeid_cast<std::shared_ptr<User>>(entity->clone());
                    user->grantees = allowed_grantees;
                    return user;
                });
            }
        }
        else
        {
            auto user = std::make_shared<User>();
            user->setName(identity.subject);
            user->authentication_methods.emplace_back(AuthenticationType::JWT);
            user->grantees = allowed_grantees;
            id = memory_storage.insert(user);
        }

        if (!isAddressAllowed(*memory_storage.read<User>(id), address))
            throwAddressNotAllowed(address);
    }

    /// The session ends when the token does: TCPHandler checks valid_until before every query.
    AuthenticationData authentication(AuthenticationType::JWT);
    authentication.setValidUntil(identity.expires_at);

    return AuthResult{
        .user_id = id,
        .authentication_data = authentication,
        .user_name = identity.subject,
        .roles = std::move(roles),
        .org = identity.org,
    };
}


std::optional<UUID> IAMAccessStorage::findImpl(AccessEntityType type, const String & name) const
{
    std::lock_guard lock(mutex);
    return memory_storage.find(type, name);
}


std::vector<UUID> IAMAccessStorage::findAllImpl(AccessEntityType type) const
{
    std::lock_guard lock(mutex);
    return memory_storage.findAll(type);
}


bool IAMAccessStorage::exists(const UUID & id) const
{
    std::lock_guard lock(mutex);
    return memory_storage.exists(id);
}


AccessEntityPtr IAMAccessStorage::readImpl(const UUID & id, bool throw_if_not_exists) const
{
    std::lock_guard lock(mutex);
    return memory_storage.read(id, throw_if_not_exists);
}


std::optional<std::pair<String, AccessEntityType>> IAMAccessStorage::readNameWithTypeImpl(const UUID & id, bool throw_if_not_exists) const
{
    std::lock_guard lock(mutex);
    return memory_storage.readNameWithType(id, throw_if_not_exists);
}

}

#endif
