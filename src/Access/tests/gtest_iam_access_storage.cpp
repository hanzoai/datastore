#include "config.h"

#if USE_JWT_CPP && USE_SSL

#include <Access/AccessControl.h>
#include <Access/Credentials.h>
#include <Access/IAMAccessStorage.h>
#include <Access/MemoryAccessStorage.h>
#include <Access/Role.h>
#include <Access/User.h>
#include <Access/tests/IAMTestIssuer.h>
#include <Common/Exception.h>
#include <Interpreters/ClientInfo.h>

#include <Poco/JSON/Object.h>
#include <Poco/JSON/Parser.h>
#include <Poco/Net/IPAddress.h>
#include <Poco/Util/XMLConfiguration.h>

#include <gtest/gtest.h>

#include <algorithm>
#include <sstream>

using namespace DB;
using namespace DB::IAMTest;

namespace DB::ErrorCodes
{
    extern const int AUTHENTICATION_FAILED;
    extern const int BAD_ARGUMENTS;
}

namespace
{

/// The file the image bakes into config.d (docker/server/datastore-iam.xml), not a copy of it: these
/// tests hold the deployment's own rules to what they must grant.
constexpr char deployment_config[] = {
#embed "../../../docker/server/datastore-iam.xml"
};

Poco::AutoPtr<Poco::Util::XMLConfiguration> parseConfig(const String & xml)
{
    std::istringstream stream(xml); // STYLE_CHECK_ALLOW_STD_STRING_STREAM
    return new Poco::Util::XMLConfiguration(stream);
}

/// The deployment's directory, pointed at the test issuer and nothing else changed.
Poco::AutoPtr<Poco::Util::XMLConfiguration> deploymentConfig()
{
    auto config = parseConfig(String(deployment_config, sizeof(deployment_config)));
    EXPECT_EQ(config->getString("user_directories.iam.issuer"), "https://hanzo.id");
    config->setString("user_directories.iam.issuer", issuer);
    return config;
}

class IAMAccessStorageTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        /// Each org signs with its own key; SuperAdmin holds only under the admin org's.
        hanzo_key = std::make_unique<TestKey>(makeKey("cert-hanzo", "RS256"));
        admin_key = std::make_unique<TestKey>(makeKey("cert-admin", "RS256"));
        test_issuer.keys = jwks({hanzo_key.get(), admin_key.get()});

        /// Roles are ordinary SQL objects; here they live in a memory directory in front of the IAM one.
        access_control = std::make_unique<AccessControl>();
        access_control->addMemoryStorage("memory", false);
        memory = access_control->getStorages().front();
        for (const auto * name : {"tenant", "sink", "writer", "schema", "platform", "reader", "superadmin", "outsider"})
        {
            auto role = std::make_shared<Role>();
            role->setName(name);
            roles[name] = memory->insert(role);
        }

        auto config = deploymentConfig();
        iam = std::make_shared<IAMAccessStorage>("iam", *access_control, *config, "user_directories.iam", test_issuer.fetch());
        access_control->addStorage(iam);
    }

    AuthResult authenticate(const String & token) const
    {
        return access_control->authenticate(JWTCredentials{token}, Poco::Net::IPAddress{"10.0.0.1"}, ClientInfo{});
    }

    std::vector<UUID> rolesNamed(const std::vector<String> & names) const
    {
        std::vector<UUID> ids;
        for (const auto & name : names)
            ids.push_back(roles.at(name));
        return ids;
    }

    /// A person whose membership set is `orgs` (home first), minted through an application of the
    /// org `app_org` (the value IAM stamps into `owner`).
    static String person(const TestKey & signing_key, const String & subject, const std::vector<String> & orgs, const String & app_org = "hanzo")
    {
        return sign(
            claims(signing_key, {"orgs"})
                .set_subject(subject)
                .set_payload_claim("orgs", memberships(orgs))
                .set_payload_claim("owner", jwt::claim(app_org)),
            signing_key);
    }

    /// A client_credentials token of the client `application`, as IAM mints it for the platform row
    /// admin/<application> (`sub`), an application serving the org `app_org` (`owner`).
    static String program(const TestKey & signing_key, const String & application, const String & app_org)
    {
        return programOfRow(signing_key, "admin/" + application, application, app_org);
    }

    /// A client_credentials token of the application row `row` (`sub`), held by the client `client` (`azp`).
    static String programOfRow(const TestKey & signing_key, const String & row, const String & client, const String & app_org)
    {
        return sign(
            claims(signing_key, {"orgs"})
                .set_subject(row)
                .set_payload_claim("owner", jwt::claim(app_org))
                .set_payload_claim("azp", jwt::claim(client))
                .set_payload_claim("type", jwt::claim(String("application"))),
            signing_key);
    }

    RolesOrUsersSet granteesOf(const AuthResult & result) const { return access_control->read<User>(result.user_id)->grantees; }

    std::unique_ptr<TestKey> hanzo_key;
    std::unique_ptr<TestKey> admin_key;
    TestIssuer test_issuer;
    std::unique_ptr<AccessControl> access_control;
    std::shared_ptr<IAccessStorage> memory;
    std::shared_ptr<IAMAccessStorage> iam;
    std::map<String, UUID> roles;
};

}


TEST_F(IAMAccessStorageTest, PersonGetsTenantAndReaderInTheirHomeOrg)
{
    const auto result = authenticate(person(*hanzo_key, "acme/alice", {"acme", "zoo"}));

    EXPECT_EQ(result.user_name, "acme/alice");
    EXPECT_EQ(result.org, "acme");
    EXPECT_EQ(result.roles, rolesNamed({"tenant", "reader"}));
    EXPECT_EQ(result.authentication_data.getType(), AuthenticationType::JWT);
    EXPECT_GT(result.authentication_data.getValidUntil(), 0);

    /// The user is ephemeral and holds nothing itself: what it may do comes with each token.
    const auto user = access_control->read<User>(result.user_id);
    EXPECT_EQ(user->getName(), "acme/alice");
    EXPECT_TRUE(user->granted_roles.isEmpty());
    EXPECT_TRUE(iam->exists(result.user_id));
    EXPECT_TRUE(iam->isReadOnly());
}

TEST_F(IAMAccessStorageTest, OwnerDecidesNothing)
{
    /// Signing in through an application the admin org owns: `owner` is admin, the key is admin's.
    /// The tenant is still the person's home org, and nobody becomes SuperAdmin by picking an app.
    const auto result = authenticate(person(*admin_key, "acme/alice", {"acme"}, "admin"));
    EXPECT_EQ(result.org, "acme");
    EXPECT_EQ(result.roles, rolesNamed({"tenant", "reader"}));

    /// A shared application of another org does not move the tenant either.
    EXPECT_EQ(authenticate(person(*hanzo_key, "acme/alice", {"acme"}, "zoo")).org, "acme");
}

TEST_F(IAMAccessStorageTest, ProgramIsMappedByTheApplicationRowItWasMintedFor)
{
    /// The event app: the only identity that inserts into event.fact, and it reads nothing.
    const auto event = authenticate(program(*hanzo_key, "hanzo-event", "hanzo"));
    EXPECT_EQ(event.roles, rolesNamed({"tenant", "sink"}));
    EXPECT_EQ(event.org, "");  /// no membership granted: a program's `owner` is not its org

    /// The telemetry plane, which also runs its own schema's migrations.
    EXPECT_EQ(authenticate(program(*hanzo_key, "hanzo-o11y", "hanzo")).roles, rolesNamed({"tenant", "writer", "schema"}));

    /// The cloud host: its own hanzo database. Never the sink, and no read of the event plane.
    EXPECT_EQ(authenticate(program(*hanzo_key, "hanzo-cloud", "hanzo")).roles, rolesNamed({"tenant", "platform"}));

    /// An application no rule names gets only the baseline.
    EXPECT_EQ(authenticate(program(*hanzo_key, "acme-crm", "acme")).roles, rolesNamed({"tenant"}));

    /// A person is never a program: a human who signs in through one of these applications is a reader.
    for (const auto * application : {"hanzo-event", "hanzo-o11y", "hanzo-cloud"})
    {
        const auto human = sign(
            claims(*hanzo_key).set_subject("hanzo/bob").set_payload_claim("azp", jwt::claim(String(application))), *hanzo_key);
        EXPECT_EQ(authenticate(human).roles, rolesNamed({"tenant", "reader"})) << application;
    }

    /// Nor is a token that says `type` is anything but IAM's word for a program.
    const auto almost = sign(
        claims(*hanzo_key, {"orgs"})
            .set_subject("hanzo/hanzo-event")
            .set_payload_claim("azp", jwt::claim(String("hanzo-event")))
            .set_payload_claim("type", jwt::claim(String("program"))),
        *hanzo_key);
    EXPECT_EQ(authenticate(almost).roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, ClientIdAloneIsNobody)
{
    /// A tenant registers the client id `hanzo-event` in its own org before the platform does, and mints
    /// a client_credentials token for the datastore. IAM signs its own row, evilcorp/hanzo-event, as
    /// `sub`: whatever the client id, the membership or the key, that is a tenant's program.
    const auto squatter = sign(
        claims(*hanzo_key, {"orgs"})
            .set_subject("evilcorp/hanzo-event")
            .set_payload_claim("owner", jwt::claim(String("evilcorp")))
            .set_payload_claim("azp", jwt::claim(String("hanzo-event")))
            .set_payload_claim("type", jwt::claim(String("application")))
            .set_payload_claim("orgs", memberships({"evilcorp"})),
        *hanzo_key);
    const auto result = authenticate(squatter);
    EXPECT_EQ(result.roles, rolesNamed({"tenant"}));
    EXPECT_EQ(result.org, "evilcorp");
    for (const auto * application : {"hanzo-o11y", "hanzo-cloud"})
        EXPECT_EQ(authenticate(programOfRow(*hanzo_key, String("evilcorp/") + application, application, "evilcorp")).roles, rolesNamed({"tenant"}));

    /// The platform's row, held by another client (a delegated or exchanged token), is not that program.
    EXPECT_EQ(authenticate(programOfRow(*hanzo_key, "admin/hanzo-event", "hanzo-sandbox", "hanzo")).roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, GrantsReachOnlyThePlanesRoles)
{
    /// A schema's owner holds a grant option on its plane. What it may name in a GRANT is the configured
    /// set, never a user of another directory or another role.
    const auto o11y = authenticate(program(*hanzo_key, "hanzo-o11y", "hanzo"));
    const auto grantees = granteesOf(o11y);
    EXPECT_FALSE(grantees.all);
    for (const auto * name : {"reader", "writer", "sink"})
        EXPECT_TRUE(grantees.match(roles.at(name))) << name;
    for (const auto * name : {"tenant", "schema", "platform", "superadmin", "outsider"})
        EXPECT_FALSE(grantees.match(roles.at(name))) << name;
    auto legacy = std::make_shared<User>();
    legacy->setName("legacy");
    EXPECT_FALSE(grantees.match(memory->insert(legacy)));

    /// So does the host, and so does a person.
    EXPECT_EQ(granteesOf(authenticate(program(*hanzo_key, "hanzo-cloud", "hanzo"))), grantees);
    EXPECT_EQ(granteesOf(authenticate(person(*hanzo_key, "acme/alice", {"acme"}))), grantees);

    /// SuperAdmin's grants may name anyone. One subject's grantees follow its latest token.
    EXPECT_EQ(granteesOf(authenticate(person(*admin_key, "admin/z", {"admin"}, "admin"))), RolesOrUsersSet::AllTag{});
    EXPECT_EQ(granteesOf(authenticate(person(*hanzo_key, "admin/z", {"admin"}, "admin"))), grantees);
    EXPECT_EQ(granteesOf(authenticate(person(*admin_key, "admin/z", {"admin"}, "admin"))), RolesOrUsersSet::AllTag{});

    /// A configured role that does not exist is left out, never matched by accident.
    access_control->remove(roles.at("sink"));
    const auto before = authenticate(program(*hanzo_key, "hanzo-o11y", "hanzo"));
    EXPECT_FALSE(granteesOf(before).match(roles.at("sink")));

    /// The schema's migration creates the role and grants to it in the one session it logged in with:
    /// the role is a grantee of that login from the moment it exists. SuperAdmin's stay everyone.
    auto sink = std::make_shared<Role>();
    sink->setName("sink");
    const auto created = access_control->insert(sink);
    EXPECT_TRUE(granteesOf(before).match(created));
    EXPECT_FALSE(granteesOf(before).match(roles.at("outsider")));
    EXPECT_EQ(granteesOf(authenticate(person(*admin_key, "admin/z", {"admin"}, "admin"))), RolesOrUsersSet::AllTag{});
}

TEST_F(IAMAccessStorageTest, SuperAdminIsHomeOrgAdminUnderTheAdminKey)
{
    const auto admin = authenticate(person(*admin_key, "admin/z", {"admin"}, "admin"));
    EXPECT_EQ(admin.org, "admin");
    EXPECT_EQ(admin.roles, rolesNamed({"tenant", "reader", "superadmin"}));

    /// The same claims under another org's key are an ordinary person of the admin org.
    EXPECT_EQ(authenticate(person(*hanzo_key, "admin/z", {"admin"}, "admin")).roles, rolesNamed({"tenant", "reader"}));

    /// Membership of admin next to a brand home org is not SuperAdmin, nor is a look-alike org.
    EXPECT_EQ(authenticate(person(*admin_key, "hanzo/z", {"hanzo", "admin"}, "admin")).roles, rolesNamed({"tenant", "reader"}));
    EXPECT_EQ(authenticate(person(*admin_key, "Admin/z", {"Admin"}, "Admin")).roles, rolesNamed({"tenant", "reader"}));

    /// A program never is, whatever org its application belongs to and whatever it was granted.
    EXPECT_EQ(authenticate(program(*admin_key, "admin-ops", "admin")).roles, rolesNamed({"tenant"}));
    const auto granted_admin = sign(
        claims(*admin_key, {"orgs"})
            .set_subject("admin/ops")
            .set_payload_claim("orgs", memberships({"admin"}))
            .set_payload_claim("azp", jwt::claim(String("admin-ops")))
            .set_payload_claim("type", jwt::claim(String("application"))),
        *admin_key);
    EXPECT_EQ(authenticate(granted_admin).roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, TokenWithoutMembershipsHasNoOrgAndIsNoPerson)
{
    const auto result = authenticate(sign(claims(*hanzo_key, {"orgs"}).set_subject("acme/carol"), *hanzo_key));
    EXPECT_EQ(result.org, "");
    EXPECT_EQ(result.roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, OneSubjectTwoTokensStayApart)
{
    /// One subject, two tokens that say different things: one ephemeral user, two authorizations,
    /// neither written onto the user where the other session could pick it up.
    const auto in_acme = authenticate(person(*hanzo_key, "hanzo/dan", {"acme"}));
    const auto without = authenticate(sign(claims(*hanzo_key, {"orgs"}).set_subject("hanzo/dan"), *hanzo_key));
    EXPECT_EQ(in_acme.user_id, without.user_id);
    EXPECT_EQ(in_acme.org, "acme");
    EXPECT_EQ(without.org, "");
    EXPECT_NE(in_acme.roles, without.roles);
    EXPECT_TRUE(access_control->read<User>(in_acme.user_id)->granted_roles.isEmpty());
}

TEST_F(IAMAccessStorageTest, RejectsBadTokens)
{
    const auto forger = makeKey("cert-hanzo", "RS256");
    for (const auto & token : {
             person(forger, "admin/z", {"admin"}),                                              /// forged signature
             sign(claims(*hanzo_key).set_issuer("https://evil.test"), *hanzo_key),              /// wrong issuer
             sign(claims(*hanzo_key).set_audience("console"), *hanzo_key),                      /// wrong audience
             sign(claims(*hanzo_key).set_expires_at(Clock::now() - std::chrono::hours(1)), *hanzo_key), /// expired
             claims(*hanzo_key).sign(jwt::algorithm::none{}),                                   /// alg none
             sign(claims(*hanzo_key).set_key_id("cert-unknown"), *hanzo_key),                   /// unknown kid
             sign(claims(*hanzo_key).set_payload_claim("orgs", jwt::claim(String("admin"))), *hanzo_key), /// malformed orgs
         })
    {
        try
        {
            authenticate(token);
            ADD_FAILURE() << "token was accepted";
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::AUTHENTICATION_FAILED) << e.message();
        }
    }
}

TEST_F(IAMAccessStorageTest, PasswordsAreNotForThisDirectory)
{
    EXPECT_FALSE(iam->authenticate(
        BasicCredentials{"acme/alice", "secret"}, Poco::Net::IPAddress{"10.0.0.1"},
        access_control->getExternalAuthenticators(), ClientInfo{}, /* throw_if_user_not_exists = */ false,
        /* allow_no_password = */ true, /* allow_plaintext_password = */ true));
}

TEST_F(IAMAccessStorageTest, SubjectThatIsAnotherDirectorysUserIsRefused)
{
    auto user = std::make_shared<User>();
    user->setName("acme/mallory");
    memory->insert(user);
    EXPECT_THROW(authenticate(person(*hanzo_key, "acme/mallory", {"acme"})), Exception);
}

TEST_F(IAMAccessStorageTest, MissingRoleIsNotGranted)
{
    memory->remove(roles.at("reader"));
    EXPECT_EQ(authenticate(person(*hanzo_key, "acme/erin", {"acme"})).roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, RejectsAmbiguousRules)
{
    for (const auto * rules : {
             "<rule><person/><superadmin/><role>x</role></rule>",
             "<rule><person/></rule>",
             "<rule><role>x</role></rule>",
             "<rule><application></application><role>x</role></rule>",
             "<rule><application>hanzo-event</application><role>x</role></rule>",  /// a client id is not a row
             "<rule><application>admin/</application><role>x</role></rule>",
             "<rule><application>/hanzo-event</application><role>x</role></rule>",
             "<rule><application>admin/hanzo/event</application><role>x</role></rule>",
             "<rule><org>acme</org><role>x</role></rule>",
             "<grant><person/><role>x</role></grant>",
         })
    {
        auto config = parseConfig(String("<datastore><iam><rules>") + rules + "</rules></iam></datastore>");
        try
        {
            IAMAccessStorage bad("iam", *access_control, *config, "iam", test_issuer.fetch());
            ADD_FAILURE() << "accepted " << rules;
        }
        catch (const Exception & e)
        {
            EXPECT_EQ(e.code(), ErrorCodes::BAD_ARGUMENTS) << rules;
        }
    }

    auto no_issuer = parseConfig("<datastore><iam><issuer>hanzo.id</issuer></iam></datastore>");
    EXPECT_THROW(IAMAccessStorage("iam", *access_control, *no_issuer, "iam", test_issuer.fetch()), Exception);
    auto no_kid = parseConfig("<datastore><iam><superadmin_kid></superadmin_kid></iam></datastore>");
    EXPECT_THROW(IAMAccessStorage("iam", *access_control, *no_kid, "iam", test_issuer.fetch()), Exception);
}

TEST_F(IAMAccessStorageTest, DeploymentNamesTheHanzoContract)
{
    const auto params = Poco::JSON::Parser().parse(iam->getStorageParamsJSON()).extract<Poco::JSON::Object::Ptr>();
    EXPECT_EQ(params->getValue<String>("issuer"), issuer);
    EXPECT_EQ(params->getValue<String>("audience"), "datastore");
    EXPECT_EQ(params->getValue<String>("superadmin_kid"), "cert-admin");

    const auto common = params->getArray("roles");
    ASSERT_EQ(common->size(), 1u);
    EXPECT_EQ(common->getElement<String>(0), "tenant");

    const auto grantees = params->getArray("grantees");
    ASSERT_EQ(grantees->size(), 3u);
    EXPECT_EQ(grantees->getElement<String>(0), "reader");
    EXPECT_EQ(grantees->getElement<String>(1), "writer");
    EXPECT_EQ(grantees->getElement<String>(2), "sink");

    /// Every program rule names a row of the reserved admin org, which no tenant can create.
    const auto rules = params->getArray("rules");
    size_t programs = 0;
    for (size_t i = 0; i < rules->size(); ++i)
    {
        const auto rule = rules->getObject(static_cast<unsigned>(i));
        if (rule->has("application"))
        {
            ++programs;
            EXPECT_TRUE(rule->getValue<String>("application").starts_with("admin/")) << rule->getValue<String>("application");
            EXPECT_NE(rule->getValue<String>("role"), "superadmin");
        }
    }
    EXPECT_EQ(programs, 4u);
}

TEST_F(IAMAccessStorageTest, DefaultsAreHanzoIAM)
{
    auto config = parseConfig("<datastore><iam/></datastore>");
    IAMAccessStorage defaults("iam", *access_control, *config, "iam", test_issuer.fetch());
    const auto params = Poco::JSON::Parser().parse(defaults.getStorageParamsJSON()).extract<Poco::JSON::Object::Ptr>();
    EXPECT_EQ(params->getValue<String>("issuer"), "https://hanzo.id");
    EXPECT_EQ(params->getValue<String>("audience"), "datastore");
    EXPECT_EQ(params->getValue<String>("superadmin_kid"), "cert-admin");
}

#endif
