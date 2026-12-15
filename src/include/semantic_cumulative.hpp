//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_cumulative.hpp
//
// Metric CUMULATIVEs in queries. A cumulative block aggregates, for every anchor date t, the rows whose stored date
// lies in t's window; the query's dimensions and WHERE read t instead of the stored date:
//   1. rows: the stored date __sv_c (truncated to a time spine grain), leaves __sv_i<n> (everything else the
//      dimensions / WHERE read), the aggregate arguments __sv_x<n>, filtered by the WHERE conjuncts that do not read
//      the date, from the start of the window of the earliest anchor the WHERE keeps (but over the time spine, whose
//      anchors are read from the rows)
//   2. pre-aggregated by date and leaves when every aggregate allows it, with the latest date __sv_cmax that anchors
//      never come after (but over the time spine, whose anchors stop on their own)
//   3. joined to the anchors __sv_t whose window holds __sv_c. Anchors are the distinct dates of the cumulative
//      column's table, or, for the built-in time spine, every day (period start, for a grain) from the rows' minimum
//      date to the end of the maximum's periods that the query groups by (the dated rows are materialized, so the
//      fact table is scanned once)
//   4. aggregated per dimension tuple and anchor (the dimensions read __sv_t)
//   5. one row per dimension tuple: the value at its last / first anchor, or the average over its anchors
//
//===----------------------------------------------------------------------===//

#pragma once

#include "semantic_join_scope.hpp"
#include "semantic_offsets.hpp"

namespace duckdb {

static constexpr const char *CUMULATIVE_DATE_COLUMN = "__sv_c";
static constexpr const char *CUMULATIVE_ANCHOR_COLUMN = "__sv_t";
static constexpr const char *CUMULATIVE_BOUND_COLUMN = "__sv_cmax";

//! Whether date `date` lies in the window of anchor date `anchor` (both of the cumulative column's type)
unique_ptr<ParsedExpression> SemanticCumulativeWindow(const SemanticCumulative &cumulative,
                                                      unique_ptr<ParsedExpression> date,
                                                      unique_ptr<ParsedExpression> anchor);

//! Whether `part` is a date part date_trunc truncates to (others, like dow, are accepted by date_trunc but are not
//! periods)
bool SemanticIsTruncationPart(const string &part);

//! Compiles the query's dimensions and WHERE in a cumulative block (SemanticExpressionCompiler::MappedRow): the
//! cumulative column reads the anchor `__sv_t` (shifted by the block's OFFSETs); every other column and opaque value
//! becomes a leaf, a column `__sv_i<n>` of the block's rows
class SemanticAnchorMap : public SemanticColumnMap {
public:
	SemanticAnchorMap(const SemanticTransforms &transforms, const SemanticCumulative &cumulative,
	                  const vector<idx_t> &offsets);

	unique_ptr<ParsedExpression> Column(idx_t table, const string &column,
	                                    unique_ptr<ParsedExpression> compiled) override;
	unique_ptr<ParsedExpression> Opaque(unique_ptr<ParsedExpression> compiled) override;
	//! The leaves, aliased `__sv_i<n>`
	vector<unique_ptr<ParsedExpression>> TakeLeaves();

private:
	const SemanticCumulative &cumulative;
	SemanticOffsetMap offsets;
	vector<unique_ptr<ParsedExpression>> leaves;
};

//! A cumulative block as compiled by the query compiler
struct SemanticCumulativeParts {
	//! Stage 1 (its FROM and WHERE included), with the aggregate arguments
	unique_ptr<SelectNode> rows;
	//! The stored date, read in the rows
	unique_ptr<ParsedExpression> date;
	//! SemanticAnchorMap::TakeLeaves, read in the rows
	vector<unique_ptr<ParsedExpression>> leaves;
	//! The query's dimensions, over `__sv_t` and the leaves
	vector<unique_ptr<ParsedExpression>> dimensions;
	//! The WHERE conjuncts reading the cumulative column, over `__sv_t` and the leaves; null when there are none
	unique_ptr<ParsedExpression> anchor_where;
	//! Per atom of the block, its aggregate over the rows' columns
	vector<unique_ptr<ParsedExpression>> aggregates;
};

struct SemanticCumulativeBlock {
	//! SELECT <dimensions AS __sv_d<i>> ... GROUP BY <dimensions>
	unique_ptr<SelectNode> node;
	//! Per atom of the block, its value, to select from `node`
	vector<unique_ptr<ParsedExpression>> values;
};

//! Stages 2 to 5, with the anchors read from `cumulative`'s table
SemanticCumulativeBlock BuildSemanticCumulativeBlock(ClientContext &context, const SemanticModel &model,
                                                     SemanticAliasGenerator &aliases,
                                                     optional_ptr<const SemanticTableSources> sources,
                                                     const SemanticCumulative &cumulative,
                                                     SemanticCumulativeParts parts);

} // namespace duckdb
