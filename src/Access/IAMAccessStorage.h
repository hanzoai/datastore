#pragma once

#include <Access/IAMVerifier.h>
#include <Access/MemoryAccessStorage.h>
#include <Access/RolesOrUsersSet.h>
#include <base/scope_guard.h>

#include <mutex>


namespace Poco::Util
{
    class AbstractConfiguration;
}


namespace DB
{
class AccessControl;

/// A user directory backed by Hanzo IAM. Nothing is stored and there is no password: a caller
/// presents an IAM access token (JWTCredentials), the directory verifies it (IAMVerifier), and the
/// user it authenticates is ephemeral, named by the token's `sub`, held in memory with no roles of
/// its own. What the caller may do is decided from the token, per session:
///   - AuthResult::roles: the roles every identity holds (`roles`), plus those the `rules` grant;
///   - AuthResult::org: the bearer's home org (IAMIdentity::org), read in SQL as currentOrg().
/// Roles and row policies are ordinary SQL objects; this directory only decides which roles a token holds.
///
/// The one thing kept on the user is User::grantees, which InterpreterGrantQuery reads from the user
/// alone: a GRANT made under an IAM identity may name only the roles in `grantees`, so a role holding a
/// grant option (a schema's owner) cannot hand rights to a password user or to a role outside the set.
/// SuperAdmin's grants may name any role or user. A subject's grantees follow its latest token, and every
/// user's follow the roles that exist: a role created after a login (the schema's migration creates the
/// roles its grants then name, in one session) is a grantee of that login from the moment it exists.
///
///     <user_directories>
///         <iam>
///             <issuer>https://hanzo.id</issuer>            <!-- default -->
///             <audience>datastore</audience>               <!-- default -->
///             <superadmin_kid>cert-admin</superadmin_kid>  <!-- default -->
///             <roles><tenant/></roles>                     <!-- granted to every identity -->
///             <grantees><reader/></grantees>               <!-- default: none -->
///             <rules>
///                 <!-- a program: a token IAM signed `type: application` for this application row (sub),
///                      held by its own client (azp = the row's name) -->
///                 <rule><application>admin/hanzo-event</application><role>sink</role></rule>
///                 <!-- a person: not a program, and a member of at least one org -->
///                 <rule><person/><role>reader</role></rule>
///                 <!-- SuperAdmin: a person whose home org is admin, signed with superadmin_kid -->
///                 <rule><superadmin/><role>superadmin</role></rule>
///             </rules>
///         </iam>
///     </user_directories>
class IAMAccessStorage : public IAccessStorage
{
public:
    static constexpr char STORAGE_TYPE[] = "iam";

    /// `fetch` replaces the HTTP GET used to read the issuer's discovery document and JWKS.
    IAMAccessStorage(
        const String & storage_name_,
        AccessControl & access_control_,
        const Poco::Util::AbstractConfiguration & config,
        const String & prefix,
        IAMVerifier::Fetch fetch = {});

    const char * getStorageType() const override { return STORAGE_TYPE; }
    String getStorageParamsJSON() const override;
    bool isReadOnly() const override { return true; }
    bool isEphemeral() const override { return true; }
    bool exists(const UUID & id) const override;

    /// Names of the roles `identity` holds under this directory's configuration, in configuration order.
    Strings getRoleNames(const IAMIdentity & identity) const;

    using Rule = IAMRule;

private:
    std::optional<UUID> findImpl(AccessEntityType type, const String & name) const override;
    std::vector<UUID> findAllImpl(AccessEntityType type) const override;
    AccessEntityPtr readImpl(const UUID & id, bool throw_if_not_exists) const override;
    std::optional<std::pair<String, AccessEntityType>> readNameWithTypeImpl(const UUID & id, bool throw_if_not_exists) const override;
    std::optional<AuthResult> authenticateImpl(
        const Credentials & credentials,
        const Poco::Net::IPAddress & address,
        const ExternalAuthenticators & external_authenticators,
        const ClientInfo & client_info,
        bool throw_if_user_not_exists,
        bool allow_no_password,
        bool allow_plaintext_password) const override;

    /// The configured `grantees` that exist, as a set a user's grantees can hold.
    RolesOrUsersSet resolveGrantees() const;
    /// Sets every user's grantees but SuperAdmin's to resolveGrantees(), after a role changed.
    void refreshGrantees();

    AccessControl & access_control;
    const IAMVerifier verifier;
    const Strings common_roles;
    const Strings grantees;
    const std::vector<Rule> rules;

    mutable std::mutex mutex;
    mutable MemoryAccessStorage memory_storage;

    /// Last: released first, so no notification reaches a storage being destroyed.
    scope_guard role_change_subscription;
};

}
