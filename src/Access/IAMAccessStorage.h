#pragma once

#include <Access/IAMVerifier.h>
#include <Access/MemoryAccessStorage.h>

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
///     <user_directories>
///         <iam>
///             <issuer>https://hanzo.id</issuer>            <!-- default -->
///             <audience>datastore</audience>               <!-- default -->
///             <superadmin_kid>cert-admin</superadmin_kid>  <!-- default -->
///             <roles><tenant/></roles>                     <!-- granted to every identity -->
///             <rules>
///                 <!-- a program: a token IAM signed `type: application`, issued to this application (azp) -->
///                 <rule><application>hanzo-event</application><role>sink</role></rule>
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

    struct Rule
    {
        enum class Kind : uint8_t
        {
            APPLICATION, /// a program (IAMIdentity::program) whose `azp` is `application`
            PERSON,      /// a person (IAMIdentity::person)
            SUPERADMIN,  /// SuperAdmin (IAMIdentity::superadmin)
        };

        Kind kind;
        String application;
        String role;
    };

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

    AccessControl & access_control;
    const IAMVerifier verifier;
    const Strings common_roles;
    const std::vector<Rule> rules;

    mutable std::mutex mutex;
    mutable MemoryAccessStorage memory_storage;
};

}
