#pragma once

#include <optional>

#include <Core/NamesAndTypes.h>
#include <Parsers/IAST_fwd.h>
#include <base/types.h>

namespace DB
{

/// Whether the stored min/max of a part's rows-TTL entry can be reused under a different
/// (new) TTL expression without reading any data.
///
/// The stored entry (`ttl_infos.table_ttl`) carries `min`/`max` of the rows-TTL expression
/// values over the part's rows, plus a provenance stamp (`source_expression`) recording which
/// expression they were computed under. When the table's TTL definition changes (first
/// MATERIALIZE TTL after a MODIFY TTL), the stored values no longer answer the new question -
/// unless the two expressions are related by a shift whose effect on the stored boundaries can
/// be computed without the data.
///
/// Decompose both expressions as `base(x) + interval` with a textually identical base:
///   old = base(x) + (months_o months + days_o days + secs_o seconds),
///   new = base(x) + (months_n months + days_n days + secs_n seconds)
/// Every component (`plus`/`minus` of an interval, and the interval application itself) is a
/// strictly monotone function of its argument, so min/max and the interval application commute:
///   new_min = T(old_min), new_max = T(old_max), where
///   T(t) = addMonths(addDays(addSeconds(t, secs_n - secs_o), days_n - days_o), months_n - months_o)
/// `addSeconds` is exact tick arithmetic; `addDays` is exact local-time day arithmetic,
/// DST-aware - the same DateLUT the TTL column evaluation uses; calendar units (Month/
/// Quarter/Year) are handled by the same LUT (`addMonths`, with Year = 12 and Quarter = 3
/// months) exactly. The caller applies T only to the two stored endpoints - never to the data.
/// The Day/Week and Month/Quarter/Year applications do not commute with each other in general,
/// so the composition order matters and is fixed by the contract above: seconds first (most
/// granular, DST-invariant), then days, then calendar months - matching the order in which
/// the LUT implementations compose without day-boundary drift.
struct TTLShiftDerivation
{
    /// Time-unit part of the shift (Second/Minute/Hour), applied as exact tick arithmetic.
    Int64 shift_seconds = 0;
    /// Day-group part of the shift (Day/Week, Week = 7 days), applied via DateLUT.
    Int64 shift_days = 0;
    /// Calendar part of the shift (Month/Quarter/Year reduced to months), applied via DateLUT.
    Int64 shift_months = 0;
};

/// Try to derive how the stored rows-TTL min/max of a part translate from the old expression
/// (given as the provenance stamp text persisted in ttl.txt, i.e. the
/// `formatIgnoringRedundantParentheses()` form of the expression AST) to `new_ast`, without
/// reading data. Returns std::nullopt when the pair is out of scope for the derivation, and
/// the caller must fall back to the full mutation pipeline (fail-close):
///   - the base subexpressions are not textually identical (the stored min/max describe a
///     different function of the row);
///   - sub-second interval units, non-constant interval counts or interval shapes the
///     `plus`/`minus` spine fold below cannot reduce;
///   - the stamp text does not parse as a single expression (corrupted or foreign format).
std::optional<TTLShiftDerivation> tryDeriveTTLShift(
    const String & old_expression_text,
    const ASTPtr & new_ast,
    const NamesAndTypesList & new_expression_source_columns);

}
