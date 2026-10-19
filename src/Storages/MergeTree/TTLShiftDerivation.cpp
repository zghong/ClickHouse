#include <Storages/MergeTree/TTLShiftDerivation.h>

#include <Common/IntervalKind.h>
#include <Core/Field.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ExpressionElementParsers.h>
#include <Parsers/ExpressionListParsers.h>
#include <Parsers/IAST.h>
#include <Parsers/TokenIterator.h>

namespace DB
{

namespace
{

/// A folded interval shift: signed count of months (calendar units) and days (fixed-length
/// day-group units) and seconds (time units). Any TTL interval expression of the form
/// `x +/- INTERVAL n UNIT` folds into these counters; `Year`/`Quarter` fold into months
/// (12 and 3 respectively) because `DateLUT::addMonths(t, 12)` == `addYears(t, 1)`.
struct IntervalShift
{
    Int64 seconds = 0;
    Int64 days = 0;
    Int64 months = 0;
    /// A term was seen that the counters cannot represent (sub-second units, computed
    /// intervals) - the whole derivation must bail out.
    bool unsupported = false;
};

/// Map a `toInterval<Unit>(n)` function node back to its interval kind and count. Names come
/// from `IntervalKind::toNameOfFunctionToIntervalDataType()`, which the interval parser uses
/// when building `INTERVAL n UNIT` (see ExpressionListParsers.cpp).
bool tryGetIntervalLeaf(const IAST * ast, IntervalKind::Kind & kind, Int64 & num)
{
    const auto * func = typeid_cast<const ASTFunction *>(ast);
    if (!func || !func->arguments || func->arguments->children.size() != 1)
        return false;

    const std::string_view name = func->name;
    IntervalKind::Kind parsed_kind = IntervalKind::Kind::Second;
    if (name == "toIntervalNanosecond" || name == "toIntervalMicrosecond" || name == "toIntervalMillisecond")
        return false; /// Sub-second intervals cannot map to the whole-second min/max domain.
    else if (name == "toIntervalSecond")
        parsed_kind = IntervalKind::Kind::Second;
    else if (name == "toIntervalMinute")
        parsed_kind = IntervalKind::Kind::Minute;
    else if (name == "toIntervalHour")
        parsed_kind = IntervalKind::Kind::Hour;
    else if (name == "toIntervalDay")
        parsed_kind = IntervalKind::Kind::Day;
    else if (name == "toIntervalWeek")
        parsed_kind = IntervalKind::Kind::Week;
    else if (name == "toIntervalMonth")
        parsed_kind = IntervalKind::Kind::Month;
    else if (name == "toIntervalQuarter")
        parsed_kind = IntervalKind::Kind::Quarter;
    else if (name == "toIntervalYear")
        parsed_kind = IntervalKind::Kind::Year;
    else
        return false;

    const auto * literal = func->arguments->children.front()->as<ASTLiteral>();
    if (!literal)
        return false;

    /// ParserNumber may produce UInt64, Int64 or Float64 fields depending on the token.
    if (literal->value.getType() == Field::Types::UInt64)
        num = static_cast<Int64>(literal->value.safeGet<UInt64>());
    else if (literal->value.getType() == Field::Types::Int64)
        num = literal->value.safeGet<Int64>();
    else
        return false;

    kind = parsed_kind;
    return true;
}

/// Fold an expression of chained `plus`/`minus` over interval leaves into the shift counters.
/// Returns the first node that is not itself a plus/minus node carrying an interval leaf: the
/// remaining base expression. The shift is only well-defined for a single interval spine -
/// e.g. `x + 1 DAY + 2 HOUR` folds to (days = 1, secs = 7200) - other shapes leave the spine
/// and are rejected by the textual base comparison.
IAST * foldIntervalShift(IAST & ast, IntervalShift & shift);

/// Accumulate one interval leaf into the shift counters; a sub-second unit sets
/// `shift.unsupported`, which makes the whole derivation fail.
bool addIntervalLeaf(IntervalShift & shift, IntervalKind::Kind kind, Int64 num, Int64 sign);

IAST * foldIntervalShift(IAST & ast, IntervalShift & shift)
{
    IAST * node = &ast;
    while (true)
    {
        const auto * func = typeid_cast<const ASTFunction *>(node);
        if (!func || (func->name != "plus" && func->name != "minus") || func->arguments->children.size() != 2)
            return node;

        IntervalKind::Kind kind{};
        Int64 num = 0;
        const auto & left = func->arguments->children[0];
        const auto & right = func->arguments->children[1];

        bool left_is_leaf = tryGetIntervalLeaf(left.get(), kind, num);
        bool right_is_leaf = tryGetIntervalLeaf(right.get(), kind, num);

        /// `x - INTERVAL ...`: the interval on the right side of a minus flips the sign. An
        /// interval on the left of a minus is not valid interval arithmetic for TTL.
        const Int64 sign = (func->name == "minus" && right_is_leaf) ? -1 : 1;
        if (left_is_leaf)
        {
            if (!addIntervalLeaf(shift, kind, num, sign))
                return node;
            node = right.get();
        }
        else if (right_is_leaf)
        {
            if (!addIntervalLeaf(shift, kind, num, sign))
                return node;
            node = left.get();
        }
        else
        {
            return node;
        }
    }
}

/// Accumulate one interval leaf into the shift counters. Sub-second units cannot map to the
/// whole-second min/max domain: they are rejected here by setting `unsupported`, which makes
/// the whole derivation fail.
bool addIntervalLeaf(IntervalShift & shift, IntervalKind::Kind kind, Int64 num, Int64 sign)
{
    switch (kind)
    {
        case IntervalKind::Kind::Second:
            shift.seconds += sign * num;
            return true;
        case IntervalKind::Kind::Minute:
            shift.seconds += sign * num * 60;
            return true;
        case IntervalKind::Kind::Hour:
            shift.seconds += sign * num * 3600;
            return true;
        case IntervalKind::Kind::Day:
            shift.days += sign * num;
            return true;
        case IntervalKind::Kind::Week:
            shift.days += sign * num * 7;
            return true;
        case IntervalKind::Kind::Month:
            shift.months += sign * num;
            return true;
        case IntervalKind::Kind::Quarter:
            shift.months += sign * num * 3;
            return true;
        case IntervalKind::Kind::Year:
            shift.months += sign * num * 12;
            return true;
        default:
            shift.unsupported = true;
            return true;
    }
}

/// Strip the outer +/- interval spine and return the remaining base expression. Textual
/// identity of the bases guarantees that for every row of the part, base_old(x) == base_new(x),
/// so only the outer shift differs and the stored boundaries can be reused through the
/// (monotone) shift.
const IAST * stripIntervalSpine(const ASTPtr & ast)
{
    const IAST * node = ast.get();
    while (true)
    {
        const auto * func = typeid_cast<const ASTFunction *>(node);
        if (!func || (func->name != "plus" && func->name != "minus") || func->arguments->children.size() != 2)
            break;
        IntervalKind::Kind kind{};
        Int64 num = 0;
        const auto & left = func->arguments->children[0];
        const auto & right = func->arguments->children[1];
        if (tryGetIntervalLeaf(left.get(), kind, num))
            node = right.get();
        else if (tryGetIntervalLeaf(right.get(), kind, num))
            node = left.get();
        else
            break;
    }
    return node;
}

}

std::optional<TTLShiftDerivation> tryDeriveTTLShift(
    const String & old_expression_text,
    const ASTPtr & new_ast,
    const NamesAndTypesList & /*new_expression_source_columns*/)
{
    try
    {
        /// Parse the stored stamp back into an AST. The stamp is the
        /// `formatIgnoringRedundantParentheses()` form of the writer's expression AST, which
        /// the expression parser accepts verbatim. A leftover token means the stamp is not a
        /// single expression (corrupted or foreign format) - fail close.
        ASTPtr old_ast;
        {
            Tokens old_tokens(old_expression_text.data(), old_expression_text.data() + old_expression_text.size());
            IParser::Pos old_pos(old_tokens, DBMS_DEFAULT_MAX_PARSER_DEPTH, DBMS_DEFAULT_MAX_PARSER_BACKTRACKS);
            Expected old_expected;
            if (!ParserExpressionWithOptionalAlias(false).parse(old_pos, old_ast, old_expected) || old_pos.isValid())
                return std::nullopt;
        }

        IntervalShift old_shift;
        IntervalShift new_shift;
        foldIntervalShift(*old_ast, old_shift);
        foldIntervalShift(*new_ast, new_shift);

        if (old_shift.unsupported || new_shift.unsupported)
            return std::nullopt;

        /// The base (everything outside the outer +/- interval spine) must be textually identical.
        if (stripIntervalSpine(old_ast)->formatIgnoringRedundantParentheses()
            != stripIntervalSpine(new_ast)->formatIgnoringRedundantParentheses())
            return std::nullopt;

        TTLShiftDerivation derivation;
        derivation.shift_seconds = new_shift.seconds - old_shift.seconds;
        derivation.shift_days = new_shift.days - old_shift.days;
        derivation.shift_months = new_shift.months - old_shift.months;
        return derivation;
    }
    catch (...)
    {
        /// Any unexpected parse problem must not silently produce a wrong answer: the caller
        /// falls back to the full mutation pipeline.
        return std::nullopt;
    }
}

}
