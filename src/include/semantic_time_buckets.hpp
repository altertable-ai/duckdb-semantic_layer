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
// A coarser bucket of the session's zone or of a constant zone (date_trunc('day',
// ts), CAST(ts AS DATE), ...) is computed from a stored UTC bucket of a minute or
// an hour when, over the query's range, every UTC offset of the zone is a whole
// number of the stored unit and changes at the start of a stored bucket: it is
// constant on each stored bucket.
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

class ClientContext;
class SemanticModel;

//! The unit of a stored time bucket, the finest first
enum class SemanticBucketUnit : uint8_t { MINUTE, HOUR, DAY };

//! A stored dimension that is a time bucket of a TIMESTAMP WITH TIME ZONE column
struct SemanticTimeBucket {
	//! Index of the stored dimension
	idx_t dimension;
	//! The bucketed column (a column marker, members expanded)
	unique_ptr<ParsedExpression> ts;
	SemanticBucketUnit unit;
	//! The zone, as written
	string zone;

	bool IsUtc() const;
	//! Whether coarser buckets of other zones are computed from it (CoarsenBucket): a UTC bucket of a minute or an hour
	bool Coarsens() const;
	//! minute / hour / day, as date_trunc and INTERVAL spell it
	const char *UnitName() const;
	int64_t UnitSeconds() const;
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
	//! A stored bucket of the materialized block (SemanticMaterializedBlock::time_buckets, which outlives the range)
	const SemanticTimeBucket *bucket;
	unique_ptr<SemanticRangeBound> lower;
	unique_ptr<SemanticRangeBound> upper;
	//! The WHERE conjuncts it replaces (indexes)
	set<idx_t> conjuncts;
};

//! The range the WHERE conjuncts (members expanded) put on the column of one of `buckets` (the finest bucket of it):
//! ts >= A, ts > A, ts < B, ts <= B, flipped (A <= ts), or ts BETWEEN A AND B. Null when there is none, or when the
//! conjuncts put more than one lower or upper bound on the column.
unique_ptr<SemanticTimeRange> FindTimeRange(const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
                                            const vector<const SemanticTimeBucket *> &buckets);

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
//! and, pushed into the scan of the stored rows, the same bounds on `bucket_value` compared with constants
unique_ptr<ParsedExpression> WholeBucketFilter(const SemanticTimeRange &range,
                                               unique_ptr<ParsedExpression> bucket_value);
//! Whether the buckets of `unit_seconds` of UTC instants have one UTC offset of `zone` (empty: the session's) each, a
//! whole number of the unit: the offsets at daily steps over [from - 1 day, to + 1 day] (`from` and `to` rounded out to
//! whole UTC days, up to 2200; false from before 1900, or when one is not known) are whole numbers of the unit, and on
//! a day the offset changes, it is the same at both ends of each bucket. Checked once per (zone, from, to, unit) with
//! timezone(<zone>, t), changing no setting; false when the check fails (no ICU, an unknown zone).
bool SemanticWholeOffsets(ClientContext &context, const string &zone, timestamp_t from, timestamp_t to,
                          int64_t unit_seconds);

//! The instants [from, to] a query reads of a column, -infinity (infinity) where its first (last) one is not known
struct SemanticInstantRange {
	timestamp_t from = timestamp_t::ninfinity();
	timestamp_t to = timestamp_t::infinity();

	//! This range, with the sides it does not know taken from `other`
	SemanticInstantRange Or(const SemanticInstantRange &other) const;
};

//! The instants the bounds of `range` (null: no range) allow: a missing bound, or one that is NULL, infinite or cannot
//! be evaluated when planning (a parameter), is not known
SemanticInstantRange EvaluateTimeRange(ClientContext &context, optional_ptr<const SemanticTimeRange> range);

//! `expanded` (members expanded), a bucket Q(ts) of `bucket.ts` in the session's zone or in a constant zone z, over
//! the stored rows: Q(start(bucket_value)), when it is constant on each stored bucket; or null. Q is
//!   date_trunc('<hour | day | week | month | quarter | year>', t),
//!   CAST(t AS DATE) or CAST(CAST(t AS TIMESTAMP) AS DATE)
//! with t ts or timezone('<z>', ts). `bucket` must coarsen (SemanticTimeBucket::Coarsens), the offsets of the zone
//! over the instants the query reads of the column (`instants`, evaluated only for such a Q; every one must be known)
//! whole numbers of its unit changing at its buckets' starts (SemanticWholeOffsets), and the session's calendar
//! gregorian.
unique_ptr<ParsedExpression> CoarsenBucket(ClientContext &context, const ParsedExpression &expanded,
                                           const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> bucket_value,
                                           const std::function<SemanticInstantRange()> &instants);

//! The finite rows of the range in the partial bucket at its start (ts < C1) or at its end (ts >= greatest(C1, C2)),
//! `ts` being the column's value
unique_ptr<ParsedExpression> EdgeFilter(const SemanticTimeRange &range, unique_ptr<ParsedExpression> ts,
                                        bool start_edge);

} // namespace duckdb
