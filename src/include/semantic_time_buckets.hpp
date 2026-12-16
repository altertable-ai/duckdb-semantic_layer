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
// buckets at the edges, read from the sources (SemanticStoredTimes::Range).
// A coarser bucket of the session's zone or of a constant zone (date_trunc('day',
// ts), CAST(ts AS DATE), ...) is computed from a stored UTC bucket of a minute or
// an hour when, over the query's range, every UTC offset of the zone is a whole
// number of the stored unit and changes at the start of a stored bucket: it is
// constant on each stored bucket (SemanticStoredTimes::Coarsen).
//
//===----------------------------------------------------------------------===//

#pragma once

#include <functional>

#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/unordered_map.hpp"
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

//! Whether the bucket `bucket_value` is a whole bucket of the range:
//!   start(h) >= C1 AND end(h) <= C2 AND P_lo(start(h)) AND P_hi(end(h) - INTERVAL 1 microsecond)
//! and, pushed into the scan of the stored rows, the same bounds on `bucket_value` compared with constants. C1 is the
//! start of the first whole bucket of the range (-infinity without a lower bound), C2 the end of its last one
//! (infinity without an upper bound).
unique_ptr<ParsedExpression> WholeBucketFilter(const SemanticTimeRange &range,
                                               unique_ptr<ParsedExpression> bucket_value);
//! The finite rows of the range in the partial bucket at its start (ts < C1) or at its end (ts >= greatest(C1, C2)),
//! `ts` being the column's value
unique_ptr<ParsedExpression> EdgeFilter(const SemanticTimeRange &range, unique_ptr<ParsedExpression> ts,
                                        bool start_edge);

//! The instants [from, to] a query reads of a column, -infinity (infinity) where its first (last) one is not known
struct SemanticInstantRange {
	timestamp_t from = timestamp_t::ninfinity();
	timestamp_t to = timestamp_t::infinity();
};

//! The stored time buckets of a block's rows as one query reads them, for one stored block and the conjuncts of one
//! query's WHERE (members expanded). Each part is found when first asked for.
class SemanticStoredTimes {
public:
	//! The instants the rows read hold in the column of a stored bucket
	using InstantsFunction = std::function<SemanticInstantRange(const SemanticTimeBucket &bucket)>;
	//! The value of a stored dimension over the stored rows
	using DimensionFunction = std::function<unique_ptr<ParsedExpression>(idx_t dimension)>;

	//! `buckets` (of a block of home table `home`) and `expanded_conjuncts` must outlive it
	SemanticStoredTimes(ClientContext &context, const vector<SemanticTimeBucket> &buckets, idx_t home,
	                    const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
	                    InstantsFunction stored_instants);

	//! The range filter the conjuncts put on the column of a UTC bucket of the home table (the finest bucket of it):
	//! ts >= A, ts > A, ts < B, ts <= B, flipped (A <= ts), or ts BETWEEN A AND B. Null when there is none, when the
	//! conjuncts put more than one lower or upper bound on the column, or when a bound calls a volatile function
	//! (evaluated more than once, its values would differ).
	optional_ptr<const SemanticTimeRange> Range();

	//! `expanded` (members expanded), a bucket Q(ts) of the column of a stored UTC bucket of a minute or an hour, in
	//! the session's zone or in a constant zone z, over the stored rows: Q(start(h)) with h the stored bucket; or null.
	//! Q is
	//!   date_trunc('<hour | day | week | month | quarter | year>', t),
	//!   CAST(t AS DATE) or CAST(CAST(t AS TIMESTAMP) AS DATE)
	//! with t ts or timezone('<z>', ts). Over the instants the query reads of the column (those the conjuncts allow,
	//! and where they do not bound them, those of the rows read), the UTC offsets of the zone must be whole numbers of
	//! the stored unit changing at the start of a stored bucket, so that Q is constant on each, and the session's
	//! calendar gregorian.
	unique_ptr<ParsedExpression> Coarsen(const ParsedExpression &expanded, const DimensionFunction &dimension);

private:
	unique_ptr<SemanticTimeRange> FindRange(const vector<const SemanticTimeBucket *> &candidates) const;
	SemanticInstantRange Instants(const SemanticTimeBucket &bucket);

	ClientContext &context;
	const vector<SemanticTimeBucket> &buckets;
	idx_t home;
	const vector<unique_ptr<ParsedExpression>> &conjuncts;
	InstantsFunction stored_instants;
	bool range_found = false;
	unique_ptr<SemanticTimeRange> range;
	unordered_map<const SemanticTimeBucket *, SemanticInstantRange> instants;
};

} // namespace duckdb
