#include <Columns/ColumnConst.h>
#include <Core/Field.h>
#include <DataTypes/DataTypeNullable.h>
#include <DataTypes/DataTypeString.h>
#include <Functions/FunctionFactory.h>
#include <Functions/IFunction.h>
#include <Interpreters/Context.h>


namespace DB
{
namespace
{

/// The organization the caller's credential acts in: the home org of the Hanzo IAM access token the
/// session authenticated with, the first entry of its signed `orgs` (Context::getOrg). NULL when the
/// credential names no organization, which includes every login that is not an IAM token. NULL, not
/// '', so that a row policy `USING org = currentOrg()` matches no row for such a caller, including
/// rows whose org is ''.
class FunctionCurrentOrg final : public IFunction
{
    const String org;

public:
    static constexpr auto name = "currentOrg";

    static FunctionPtr create(ContextPtr context) { return std::make_shared<FunctionCurrentOrg>(context->getOrg()); }

    explicit FunctionCurrentOrg(const String & org_) : org{org_} {}

    String getName() const override { return name; }
    size_t getNumberOfArguments() const override { return 0; }

    DataTypePtr getReturnTypeImpl(const DataTypes & /*arguments*/) const override
    {
        return std::make_shared<DataTypeNullable>(std::make_shared<DataTypeString>());
    }

    /// Constant within a query (so it folds, and `org = currentOrg()` prunes by the primary key), but not
    /// across queries: two callers of the same query text read different rows.
    bool isDeterministic() const override { return false; }
    bool isDeterministicInScopeOfQuery() const override { return true; }

    bool isSuitableForShortCircuitArgumentsExecution(const DataTypesWithConstInfo & /*arguments*/) const override { return false; }

    ColumnPtr executeImpl(const ColumnsWithTypeAndName &, const DataTypePtr & result_type, size_t input_rows_count) const override
    {
        if (org.empty())
            return result_type->createColumnConst(input_rows_count, Field{});
        return result_type->createColumnConst(input_rows_count, org);
    }
};

}

REGISTER_FUNCTION(CurrentOrg)
{
    FunctionDocumentation::Description description = R"(
Returns the organization the current credential acts in: the home org of the Hanzo IAM access token the
session authenticated with, which is the first entry of its signed `orgs` membership set. Returns `NULL` when the credential names no organization, which includes
every login that is not an IAM token.

It is the function row policies confine a tenant with: `CREATE ROW POLICY ... USING org = currentOrg()`
shows each caller the rows of its own organization, and no rows at all to a caller without one.
    )";
    FunctionDocumentation::Syntax syntax = "currentOrg()";
    FunctionDocumentation::Arguments arguments = {};
    FunctionDocumentation::ReturnedValue returned_value = {"The organization of the current credential, or `NULL`.", {"Nullable(String)"}};
    FunctionDocumentation::Examples examples = {
    {
        "Usage example", R"(
SELECT currentOrg()
        )",
        R"(
┌─currentOrg()─┐
│ hanzo        │
└──────────────┘
        )"
    }};
    FunctionDocumentation::IntroducedIn introduced_in = {26, 7};
    FunctionDocumentation::Category category = FunctionDocumentation::Category::Other;
    FunctionDocumentation documentation = {description, syntax, arguments, {}, returned_value, examples, introduced_in, category};

    factory.registerFunction<FunctionCurrentOrg>(documentation);
}

}
