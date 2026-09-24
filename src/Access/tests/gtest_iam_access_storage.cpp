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

/// The Hanzo deployment's rules (docker/server/datastore-iam.xml), pointed at the test issuer.
const String directory_config = R"(
<datastore>
    <user_directories>
        <iam>
            <issuer>https://iam.test</issuer>
            <audience>datastore</audience>
            <roles><tenant/></roles>
            <rules>
                <rule><application>hanzo-cloud</application><role>sink</role></rule>
                <rule><application>hanzo-o11y</application><role>writer</role></rule>
                <rule><person/><role>reader</role></rule>
                <rule><superadmin/><role>superadmin</role></rule>
            </rules>
        </iam>
    </user_directories>
</datastore>
)";

Poco::AutoPtr<Poco::Util::XMLConfiguration> parseConfig(const String & xml)
{
    std::istringstream stream(xml); // STYLE_CHECK_ALLOW_STD_STRING_STREAM
    return new Poco::Util::XMLConfiguration(stream);
}

class IAMAccessStorageTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        key = std::make_unique<TestKey>(makeKey("cert-hanzo", "RS256"));
        test_issuer.keys = jwks({key.get()});

        /// Roles are ordinary SQL objects; here they live in a memory directory in front of the IAM one.
        access_control = std::make_unique<AccessControl>();
        access_control->addMemoryStorage("memory", false);
        memory = access_control->getStorages().front();
        for (const auto * name : {"tenant", "sink", "writer", "reader", "superadmin"})
        {
            auto role = std::make_shared<Role>();
            role->setName(name);
            roles[name] = memory->insert(role);
        }

        auto config = parseConfig(directory_config);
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

    static String person(const TestKey & signing_key, const String & subject, const String & org)
    {
        return sign(claims(signing_key).set_subject(subject).set_payload_claim("owner", jwt::claim(org)), signing_key);
    }

    static String program(const TestKey & signing_key, const String & application, const String & org)
    {
        return sign(
            claims(signing_key)
                .set_subject("admin/" + application)
                .set_payload_claim("owner", jwt::claim(org))
                .set_payload_claim("azp", jwt::claim(application))
                .set_payload_claim("type", jwt::claim(String("application"))),
            signing_key);
    }

    std::unique_ptr<TestKey> key;
    TestIssuer test_issuer;
    std::unique_ptr<AccessControl> access_control;
    std::shared_ptr<IAccessStorage> memory;
    std::shared_ptr<IAMAccessStorage> iam;
    std::map<String, UUID> roles;
};

}


TEST_F(IAMAccessStorageTest, PersonGetsTenantAndReaderInTheirOrg)
{
    const auto result = authenticate(person(*key, "acme/alice", "acme"));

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

TEST_F(IAMAccessStorageTest, ProgramIsMappedByTheApplicationItWasIssuedTo)
{
    EXPECT_EQ(authenticate(program(*key, "hanzo-cloud", "hanzo")).roles, rolesNamed({"tenant", "sink"}));
    EXPECT_EQ(authenticate(program(*key, "hanzo-o11y", "hanzo")).roles, rolesNamed({"tenant", "writer"}));

    /// An application no rule names gets only the baseline, and a person is never a program: a human
    /// who signs in through the sink's application is still a reader, not the sink.
    EXPECT_EQ(authenticate(program(*key, "acme-crm", "acme")).roles, rolesNamed({"tenant"}));
    const auto human_in_sink_app = sign(
        claims(*key).set_subject("hanzo/bob").set_payload_claim("azp", jwt::claim(String("hanzo-cloud"))), *key);
    EXPECT_EQ(authenticate(human_in_sink_app).roles, rolesNamed({"tenant", "reader"}));
}

TEST_F(IAMAccessStorageTest, SuperAdminIsExactlyTheAdminOrg)
{
    const auto admin = authenticate(person(*key, "admin/z", "admin"));
    EXPECT_EQ(admin.org, "admin");
    EXPECT_EQ(admin.roles, rolesNamed({"tenant", "reader", "superadmin"}));

    /// Membership of `admin` in another org's token is not SuperAdmin, and neither is a look-alike org.
    const auto member = sign(
        claims(*key).set_subject("hanzo/z").set_payload_claim("groups", picojson::value(picojson::array{picojson::value("admin")})),
        *key);
    EXPECT_EQ(authenticate(member).roles, rolesNamed({"tenant", "reader"}));
    EXPECT_EQ(authenticate(person(*key, "Admin/z", "Admin")).roles, rolesNamed({"tenant", "reader"}));
}

TEST_F(IAMAccessStorageTest, TokenWithoutOrgHasNoOrg)
{
    const auto result = authenticate(sign(claims(*key, {"owner"}).set_subject("acme/carol"), *key));
    EXPECT_EQ(result.org, "");
    EXPECT_EQ(result.roles, rolesNamed({"tenant", "reader"}));
}

TEST_F(IAMAccessStorageTest, OneSubjectTwoTokensStayApart)
{
    /// The same subject under two organizations: one ephemeral user, two authorizations, neither
    /// written onto the user where the other session could pick it up.
    const auto in_acme = authenticate(person(*key, "hanzo/dan", "acme"));
    const auto in_admin = authenticate(person(*key, "hanzo/dan", "admin"));
    EXPECT_EQ(in_acme.user_id, in_admin.user_id);
    EXPECT_EQ(in_acme.org, "acme");
    EXPECT_EQ(in_admin.org, "admin");
    EXPECT_NE(in_acme.roles, in_admin.roles);
    EXPECT_TRUE(access_control->read<User>(in_acme.user_id)->granted_roles.isEmpty());
}

TEST_F(IAMAccessStorageTest, RejectsBadTokens)
{
    const auto forger = makeKey("cert-hanzo", "RS256");
    for (const auto & token : {
             person(forger, "acme/alice", "admin"),                                   /// forged signature
             sign(claims(*key).set_issuer("https://evil.test"), *key),              /// wrong issuer
             sign(claims(*key).set_audience("console"), *key),                      /// wrong audience
             sign(claims(*key).set_expires_at(Clock::now() - std::chrono::hours(1)), *key), /// expired
             claims(*key).sign(jwt::algorithm::none{}),                             /// alg none
             sign(claims(*key).set_key_id("cert-unknown"), *key),                   /// unknown kid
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
    EXPECT_THROW(authenticate(person(*key, "acme/mallory", "acme")), Exception);
}

TEST_F(IAMAccessStorageTest, MissingRoleIsNotGranted)
{
    memory->remove(roles.at("reader"));
    EXPECT_EQ(authenticate(person(*key, "acme/erin", "acme")).roles, rolesNamed({"tenant"}));
}

TEST_F(IAMAccessStorageTest, RejectsAmbiguousRules)
{
    for (const auto * rules : {
             "<rule><person/><superadmin/><role>x</role></rule>",
             "<rule><person/></rule>",
             "<rule><role>x</role></rule>",
             "<rule><application></application><role>x</role></rule>",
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
}

TEST_F(IAMAccessStorageTest, DefaultsAreHanzoIAM)
{
    auto config = parseConfig("<datastore><iam/></datastore>");
    IAMAccessStorage defaults("iam", *access_control, *config, "iam", test_issuer.fetch());
    const auto params = Poco::JSON::Parser().parse(defaults.getStorageParamsJSON()).extract<Poco::JSON::Object::Ptr>();
    EXPECT_EQ(params->getValue<String>("issuer"), "https://hanzo.id");
    EXPECT_EQ(params->getValue<String>("audience"), "datastore");
}

#endif
