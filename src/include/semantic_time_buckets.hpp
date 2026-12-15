//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_time_buckets.hpp
//
// Stored time buckets and the range filters they serve. A stored dimension
// date_trunc('<unit>', timezone('<zone>', ts)) of a TIMESTAMP WITH TIME ZONE
// column groups the rows of each bucket h, the instants [start(h), end(h)):
//   start(h) = timezone(zone, h), end(h) = timezone(zone, h + INTERVAL 1 <unit>)
// (in UTC; not in a zone whose clocks go back, where a repeated local hour starts
// an hour before timezone(zone, h), the later of its two instants).
// A range filter on ts (ts >= A AND ts < B, ...) is answered by the whole
// buckets of the range, read from the stored rows, and the rows of its partial
// buckets at the edges, read from the sources.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

class ClientContext;
class SemanticModel;

//! A stored dimension that is a time bucket of a TIMESTAMP WITH TIME ZONE column
struct SemanticTimeBucket {
	//! Index of the stored dimension
	idx_t dimension;
	//! The bucketed column (a column marker, members expanded)
	unique_ptr<ParsedExpression> ts;
	//! minute / hour / day
	string unit;
	string zone;
};

//! The time bucket `expanded` (a stored dimension, members expanded) is: date_trunc('<unit>', timezone('<zone>', ts))
//! with `ts` a TIMESTAMP WITH TIME ZONE column, the unit minute, hour or day and the zone a string constant; or null
unique_ptr<SemanticTimeBucket> RecognizeTimeBucket(const SemanticModel &model, const ParsedExpression &expanded,
                                                   idx_t dimension);

//! A bound of a range: ts <comparison> value, with `value` a constant (no column, member or subquery)
struct SemanticRangeBound {
	ExpressionType comparison;
	unique_ptr<ParsedExpression> value;
};

//! A range filter on the column of a stored bucket: at most one lower and one upper bound (null when absent)
struct SemanticTimeRange {
	const SemanticTimeBucket *bucket;
	unique_ptr<SemanticRangeBound> lower;
	unique_ptr<SemanticRangeBound> upper;
	//! The WHERE conjuncts it replaces (indexes)
	set<idx_t> conjuncts;
};

//! The range the WHERE conjuncts (members expanded) put on the column of one of `buckets` (the finest bucket of it):
//! ts >= A, ts > A, ts < B, ts <= B, flipped (A <= ts), or ts BETWEEN A AND B. Null when there is none, or when the
//! conjuncts put more than one lower or upper bound on the column.
unique_ptr<SemanticTimeRange> FindTimeRange(const SemanticModel &model,
                                            const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
                                            const vector<unique_ptr<SemanticTimeBucket>> &buckets);

//! C1, the start of the first whole bucket of the range (-infinity without a lower bound):
//!   CASE WHEN P_lo(start(A)) THEN start(A) ELSE next(A) END
unique_ptr<ParsedExpression> WholeBucketsStart(const SemanticTimeRange &range);
//! C2, the end of the last whole bucket of the range (infinity without an upper bound):
//!   CASE WHEN P_hi(next(B) - INTERVAL 1 microsecond) THEN next(B) ELSE start(B) END
unique_ptr<ParsedExpression> WholeBucketsEnd(const SemanticTimeRange &range);
//! Whether a bound of the range calls a volatile function (evaluated more than once, its values would differ)
bool HasVolatileBound(ClientContext &context, const SemanticTimeRange &range);
//! Whether the bucket `bucket_value` is a whole bucket of the range:
//!   start(h) >= C1 AND end(h) <= C2 AND P_lo(start(h)) AND P_hi(end(h) - INTERVAL 1 microsecond)
unique_ptr<ParsedExpression> WholeBucketFilter(const SemanticTimeRange &range,
                                               unique_ptr<ParsedExpression> bucket_value);
//! The finite rows of the range in the partial bucket at its start (ts < C1) or at its end (ts >= greatest(C1, C2)),
//! `ts` being the column's value
unique_ptr<ParsedExpression> EdgeFilter(const SemanticTimeRange &range, unique_ptr<ParsedExpression> ts,
                                        bool start_edge);

} // namespace duckdb
