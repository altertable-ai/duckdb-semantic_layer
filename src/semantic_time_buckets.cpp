#include "semantic_time_buckets.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "semantic_ast_helpers.hpp"
#include "semantic_markers.hpp"
#include "semantic_model.hpp"
#include "semantic_time_zone.hpp"

namespace duckdb {

namespace {

//! The string value of constant `expr`, or empty
string StringConstant(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return string();
	}
	auto value = ConstantValue(expr);
	return value.type().id() == LogicalTypeId::VARCHAR && !value.IsNull() ? StringValue::Get(value) : string();
}

//! Whether `expr` is a constant: it reads no column, member or subquery (a parameter is one)
bool IsConstant(const ParsedExpression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
	case ExpressionClass::SUBQUERY:
	case ExpressionClass::WINDOW:
	case ExpressionClass::LAMBDA:
	case ExpressionClass::STAR:
		return false;
	default:
		break;
	}
	if (SemanticMarkers::ClassifyTransform(expr).kind != SemanticTransformKind::NONE) {
		return false;
	}
	bool constant = true;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { constant = constant && IsConstant(child); });
	return constant;
}

//! Whether `expr` calls a function that is volatile (random(), nextval(), ...), a macro or an unknown function
bool IsVolatile(ClientContext &context, const ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto name = expr.Cast<FunctionExpression>().GetQualifiedName();
		Binder::BindSchemaOrCatalog(context, name);
		auto entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::SCALAR_FUNCTION_ENTRY, name),
		                               OnEntryNotFound::RETURN_NULL);
		if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY) {
			return true;
		}
		for (auto &function : entry->Cast<ScalarFunctionCatalogEntry>().functions.functions) {
			if (function->GetStability() == FunctionStability::VOLATILE) {
				return true;
			}
		}
	}
	bool result = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || IsVolatile(context, child); });
	return result;
}

bool IsLowerBound(ExpressionType comparison) {
	return comparison == ExpressionType::COMPARE_GREATERTHAN ||
	       comparison == ExpressionType::COMPARE_GREATERTHANOREQUALTO;
}

bool IsUpperBound(ExpressionType comparison) {
	return comparison == ExpressionType::COMPARE_LESSTHAN || comparison == ExpressionType::COMPARE_LESSTHANOREQUALTO;
}

unique_ptr<SemanticRangeBound> Bound(ExpressionType comparison, const ParsedExpression &value) {
	auto result = make_uniq<SemanticRangeBound>();
	result->comparison = comparison;
	result->value = value.Copy();
	return result;
}

//! The bounds conjunct `expr` puts on `ts` (none when it is not a range conjunct on it)
vector<unique_ptr<SemanticRangeBound>> ConjunctBounds(const ParsedExpression &expr, const ParsedExpression &ts) {
	vector<unique_ptr<SemanticRangeBound>> result;
	if (expr.GetExpressionClass() == ExpressionClass::BETWEEN) {
		auto &between = expr.Cast<BetweenExpression>();
		if (between.Input().Equals(ts) && IsConstant(between.LowerBound()) && IsConstant(between.UpperBound())) {
			result.push_back(Bound(ExpressionType::COMPARE_GREATERTHANOREQUALTO, between.LowerBound()));
			result.push_back(Bound(ExpressionType::COMPARE_LESSTHANOREQUALTO, between.UpperBound()));
		}
		return result;
	}
	auto type = expr.GetExpressionType();
	if (expr.GetExpressionClass() != ExpressionClass::COMPARISON || (!IsLowerBound(type) && !IsUpperBound(type))) {
		return result;
	}
	auto &comparison = expr.Cast<ComparisonExpression>();
	if (comparison.Left().Equals(ts) && IsConstant(comparison.Right())) {
		result.push_back(Bound(type, comparison.Right()));
	} else if (comparison.Right().Equals(ts) && IsConstant(comparison.Left())) {
		result.push_back(Bound(FlipComparisonExpression(type), comparison.Left()));
	}
	return result;
}

unique_ptr<ParsedExpression> StringLiteral(const string &value) {
	return ConstantExpression::FromValue(Value(value));
}

//! INTERVAL 1 <unit>
unique_ptr<ParsedExpression> UnitInterval(const string &unit) {
	return make_uniq<CastExpression>(LogicalType::INTERVAL, StringLiteral("1 " + unit));
}

//! timezone(<zone>, value): the wall clock of an instant, or the instant of a wall clock
unique_ptr<ParsedExpression> InZone(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> value) {
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(StringLiteral(bucket.zone));
	children.push_back(std::move(value));
	return Call("timezone", std::move(children));
}

//! The bucket of instant `t`: date_trunc(<unit>, timezone(<zone>, t))
unique_ptr<ParsedExpression> BucketOf(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> t) {
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(StringLiteral(bucket.UnitName()));
	children.push_back(InZone(bucket, std::move(t)));
	return Call("date_trunc", std::move(children));
}

//! The first instant of bucket `h`
unique_ptr<ParsedExpression> BucketStart(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> h) {
	return InZone(bucket, std::move(h));
}

//! The first instant after bucket `h`
unique_ptr<ParsedExpression> BucketEnd(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> h) {
	return InZone(bucket, BinaryOperator("+", std::move(h), UnitInterval(bucket.UnitName())));
}

//! The bound's value as an instant (as the comparison with the column casts it)
unique_ptr<ParsedExpression> Instant(const SemanticRangeBound &bound) {
	return make_uniq<CastExpression>(LogicalType::TIMESTAMP_TZ, bound.value->Copy());
}

//! P(value): value <comparison> bound
unique_ptr<ParsedExpression> Satisfies(const SemanticRangeBound &bound, unique_ptr<ParsedExpression> value) {
	return Compare(bound.comparison, std::move(value), bound.value->Copy());
}

unique_ptr<ParsedExpression> Infinity(bool negative) {
	return ConstantExpression::FromValue(
	    Value::TIMESTAMPTZ(negative ? timestamp_tz_t::ninfinity() : timestamp_tz_t::infinity()));
}

//! Whether `expr` is `ts` (the session's zone, `zone` left empty) or timezone('<zone>', ts)
bool IsZonedTimestamp(const ParsedExpression &expr, const ParsedExpression &ts, string &zone) {
	if (expr.Equals(ts)) {
		zone.clear();
		return true;
	}
	auto zoned = PlainCall(expr, "timezone", 2);
	if (!zoned || !Argument(*zoned, 1).Equals(ts)) {
		return false;
	}
	zone = StringConstant(Argument(*zoned, 0));
	return !zone.empty();
}

//! `expr` when it is CAST(<child> AS <type>) (not a TRY_CAST), `names` the spellings of the built-in type, else null
optional_ptr<const CastExpression> PlainCast(const ParsedExpression &expr, std::initializer_list<const char *> names) {
	if (expr.GetExpressionClass() != ExpressionClass::CAST) {
		return nullptr;
	}
	auto &cast = expr.Cast<CastExpression>();
	auto &type = cast.TargetType();
	if (cast.IsTryCast() || !type.GetChildren().empty() || !type.GetSchema().empty() || !type.GetCatalog().empty()) {
		return nullptr;
	}
	auto &name = type.GetTypeName().GetIdentifierName();
	return std::any_of(names.begin(), names.end(),
	                   [&](const char *candidate) { return StringUtil::CIEquals(name, candidate); })
	           ? &cast
	           : nullptr;
}

//! Whether `expr` is a bucket of `ts` coarser than an hour or of an hour (in the session's zone, `zone` left empty, or
//! in a constant zone): date_trunc('<hour | day | week | month | quarter | year>', t), CAST(t AS DATE) or
//! CAST(CAST(t AS TIMESTAMP) AS DATE), with t ts or timezone('<zone>', ts)
bool IsCoarseBucket(const ParsedExpression &expr, const ParsedExpression &ts, string &zone) {
	static const case_insensitive_set_t UNITS = {"hour", "day", "week", "month", "quarter", "year"};
	auto trunc = PlainCall(expr, "date_trunc", 2);
	if (trunc) {
		return UNITS.count(StringConstant(Argument(*trunc, 0))) > 0 && IsZonedTimestamp(Argument(*trunc, 1), ts, zone);
	}
	auto day = PlainCast(expr, {"date"});
	if (!day) {
		return false;
	}
	auto timestamp = PlainCast(day->Child(), {"timestamp", "timestamp_us", "datetime"});
	return IsZonedTimestamp(timestamp ? timestamp->Child() : day->Child(), ts, zone);
}

timestamp_t StartOfYear(int32_t year) {
	return Timestamp::FromDatetime(Date::FromDate(year, 1, 1), dtime_t(0));
}

//! Whether `error` must end the query instead of falling back to the sources
bool EndsQuery(const ErrorData &error) {
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
	case ExceptionType::FATAL:
	case ExceptionType::INTERNAL:
	case ExceptionType::OUT_OF_MEMORY:
		return true;
	default:
		return false;
	}
}

//! The instant of constant `value` (as the comparison with the column casts it), or `otherwise` when it is NULL or
//! infinite
timestamp_t EvaluateInstant(ClientContext &context, const ParsedExpression &value, timestamp_t otherwise) {
	auto binder = Binder::CreateBinder(context);
	ConstantBinder constant_binder(*binder, context, "semantic view");
	unique_ptr<ParsedExpression> instant = make_uniq<CastExpression>(LogicalType::TIMESTAMP_TZ, value.Copy());
	auto bound = constant_binder.Bind(instant);
	auto result = ExpressionExecutor::EvaluateScalar(context, *bound, true);
	if (result.IsNull()) {
		return otherwise;
	}
	timestamp_t instant_value(result.GetValueUnsafe<timestamp_tz_t>().value);
	return Value::IsFinite(instant_value) ? instant_value : otherwise;
}

//! The checks of SemanticWholeOffsets, by (zone, from, to, unit)
struct WholeOffsetsCache {
	static constexpr idx_t MAX_ENTRIES = 1024;

	mutex lock;
	map<std::tuple<string, int64_t, int64_t, int64_t>, bool> checks;
};

WholeOffsetsCache &GetWholeOffsetsCache() {
	static WholeOffsetsCache cache;
	return cache;
}

//! The UTC offsets of a zone, in microseconds: timezone(<zone>, t) - t, evaluated in the query's context
class ZoneOffsets {
public:
	ZoneOffsets(ClientContext &context, const string &zone) : context(context) {
		vector<unique_ptr<Expression>> children;
		children.push_back(make_uniq<BoundConstantExpression>(Value(zone)));
		children.push_back(make_uniq<BoundReferenceExpression>(LogicalType::TIMESTAMP_TZ, 0ULL));
		FunctionBinder binder(context);
		expression = binder.BindScalarFunction(Identifier(DEFAULT_SCHEMA), Identifier("timezone"), std::move(children));
	}

	vector<int64_t> Of(const vector<timestamp_t> &instants) {
		vector<int64_t> result;
		result.reserve(instants.size());
		ExpressionExecutor executor(context, *expression);
		DataChunk input;
		input.Initialize(context, {LogicalType::TIMESTAMP_TZ});
		Vector local(expression->GetReturnType());
		for (idx_t start = 0; start < instants.size(); start += STANDARD_VECTOR_SIZE) {
			auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, instants.size() - start);
			input.Reset();
			auto data = FlatVector::GetDataMutable<timestamp_tz_t>(input.data[0]);
			for (idx_t i = 0; i < count; i++) {
				data[i] = timestamp_tz_t(instants[start + i].value);
			}
			input.SetCardinality(count);
			executor.ExecuteExpression(input, local);
			auto values = local.Values<timestamp_t>();
			for (idx_t i = 0; i < count; i++) {
				result.push_back(values[i].GetValue().value - instants[start + i].value);
			}
		}
		return result;
	}

private:
	ClientContext &context;
	unique_ptr<Expression> expression;
};

//! The check of SemanticWholeOffsets over whole UTC days [from, to]: the offsets of the daily samples are whole
//! numbers of the unit, and on the days the offset changes, it is the same at both ends of every bucket
bool CheckWholeOffsets(ClientContext &context, const string &zone, timestamp_t from, timestamp_t to,
                       int64_t unit_seconds) {
	auto unit = unit_seconds * Interval::MICROS_PER_SEC;
	try {
		ZoneOffsets offsets(context, zone);
		vector<timestamp_t> days;
		for (auto day = from.value - Interval::MICROS_PER_DAY; day <= to.value + Interval::MICROS_PER_DAY;
		     day += Interval::MICROS_PER_DAY) {
			days.push_back(timestamp_t(day));
		}
		auto daily = offsets.Of(days);
		for (auto offset : daily) {
			if (offset % unit != 0) {
				return false;
			}
		}
		for (idx_t d = 0; d + 1 < days.size(); d++) {
			if (daily[d] == daily[d + 1]) {
				continue;
			}
			// the first and last instants of every bucket of the day (days start on buckets: units divide them)
			vector<timestamp_t> ends;
			for (auto start = days[d].value; start < days[d + 1].value; start += unit) {
				ends.push_back(timestamp_t(start));
				ends.push_back(timestamp_t(start + unit - 1));
			}
			auto bucket_offsets = offsets.Of(ends);
			for (idx_t b = 0; b < bucket_offsets.size(); b += 2) {
				if (bucket_offsets[b] % unit != 0 || bucket_offsets[b] != bucket_offsets[b + 1]) {
					return false;
				}
			}
		}
		return true;
	} catch (std::bad_alloc &) {
		throw;
	} catch (std::exception &ex) {
		// no ICU, an unknown zone: the buckets are not coarsened
		if (EndsQuery(ErrorData(ex))) {
			throw;
		}
		return false;
	}
}

const char *BucketUnitName(SemanticBucketUnit unit) {
	switch (unit) {
	case SemanticBucketUnit::MINUTE:
		return "minute";
	case SemanticBucketUnit::HOUR:
		return "hour";
	case SemanticBucketUnit::DAY:
		return "day";
	}
	throw InternalException("unknown time bucket unit");
}

//! The unit date_trunc truncates to, when it is one of a stored bucket
bool ParseBucketUnit(const string &name, SemanticBucketUnit &unit) {
	for (auto candidate : {SemanticBucketUnit::MINUTE, SemanticBucketUnit::HOUR, SemanticBucketUnit::DAY}) {
		if (StringUtil::CIEquals(name, BucketUnitName(candidate))) {
			unit = candidate;
			return true;
		}
	}
	return false;
}

//! The range the conjuncts put on the column of one of `buckets` (the finest bucket of it), or null: see
//! SemanticStoredTimes::Range
unique_ptr<SemanticTimeRange> FindTimeRange(const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
                                            const vector<const SemanticTimeBucket *> &buckets) {
	// the finest bucket of a column first: its partial buckets at the edges have the fewest rows
	auto ordered = buckets;
	std::stable_sort(ordered.begin(), ordered.end(),
	                 [](const SemanticTimeBucket *a, const SemanticTimeBucket *b) { return a->unit < b->unit; });
	vector<const ParsedExpression *> tried;
	for (auto *bucket : ordered) {
		if (std::any_of(tried.begin(), tried.end(),
		                [&](const ParsedExpression *ts) { return ts->Equals(*bucket->ts); })) {
			continue;
		}
		tried.push_back(bucket->ts.get());
		auto range = make_uniq<SemanticTimeRange>();
		range->bucket = bucket;
		bool valid = true;
		for (idx_t c = 0; c < expanded_conjuncts.size() && valid; c++) {
			auto bounds = ConjunctBounds(*expanded_conjuncts[c], *bucket->ts);
			if (bounds.empty()) {
				continue;
			}
			range->conjuncts.insert(c);
			for (auto &bound : bounds) {
				auto &slot = IsLowerBound(bound->comparison) ? range->lower : range->upper;
				valid = valid && !slot;
				slot = std::move(bound);
			}
		}
		if (valid && !range->conjuncts.empty()) {
			return range;
		}
	}
	return nullptr;
}

//! C1, the start of the first whole bucket of the range (-infinity without a lower bound):
//!   CASE WHEN P_lo(start(A)) THEN start(A) ELSE next(A) END
unique_ptr<ParsedExpression> WholeBucketsStart(const SemanticTimeRange &range) {
	if (!range.lower) {
		return Infinity(true);
	}
	auto &bucket = *range.bucket;
	auto &lower = *range.lower;
	auto start = [&]() {
		return BucketStart(bucket, BucketOf(bucket, Instant(lower)));
	};
	return Case(Satisfies(lower, start()), start(), BucketEnd(bucket, BucketOf(bucket, Instant(lower))));
}

//! C2, the end of the last whole bucket of the range (infinity without an upper bound):
//!   CASE WHEN P_hi(next(B) - INTERVAL 1 microsecond) THEN next(B) ELSE start(B) END
unique_ptr<ParsedExpression> WholeBucketsEnd(const SemanticTimeRange &range) {
	if (!range.upper) {
		return Infinity(false);
	}
	auto &bucket = *range.bucket;
	auto &upper = *range.upper;
	auto next = [&]() {
		return BucketEnd(bucket, BucketOf(bucket, Instant(upper)));
	};
	auto last_instant = BinaryOperator("-", next(), UnitInterval("microsecond"));
	return Case(Satisfies(upper, std::move(last_instant)), next(),
	            BucketStart(bucket, BucketOf(bucket, Instant(upper))));
}

//! Whether a bound of the range calls a volatile function
bool HasVolatileBound(ClientContext &context, const SemanticTimeRange &range) {
	for (auto *bound : {range.lower.get(), range.upper.get()}) {
		if (bound && IsVolatile(context, *bound->value)) {
			return true;
		}
	}
	return false;
}

//! Whether the buckets of `unit_seconds` of UTC instants have one UTC offset of `zone` (empty: the session's) each, a
//! whole number of the unit: the offsets at daily steps over [from - 1 day, to + 1 day] (`from` and `to` rounded out to
//! whole UTC days, up to 2200; false from before 1900, or when one is not known) are whole numbers of the unit, and on
//! a day the offset changes, it is the same at both ends of each bucket. Checked once per (zone, from, to, unit).
bool SemanticWholeOffsets(ClientContext &context, const string &zone, timestamp_t from, timestamp_t to,
                          int64_t unit_seconds) {
	auto target = zone;
	if (target.empty()) {
		// without ICU, every value is computed in UTC
		target = GetSessionTimeSetting(context).time_zone;
		if (target.empty()) {
			return true;
		}
	}
	if (!Value::IsFinite(from) || !Value::IsFinite(to)) {
		return false;
	}
	// whole UTC days (a superset: ranges relative to now() share their check). Zones kept local mean times before
	// 1900, and repeat their last rule after their last change: up to 2200 covers it.
	auto first_day = Timestamp::FromDatetime(Timestamp::GetDate(from), dtime_t(0));
	auto last_day = Timestamp::FromDatetime(Timestamp::GetDate(to), dtime_t(0));
	if (last_day < to) {
		last_day.value += Interval::MICROS_PER_DAY;
	}
	if (first_day < StartOfYear(1900)) {
		return false;
	}
	from = MinValue(first_day, StartOfYear(2200));
	to = MinValue(last_day, StartOfYear(2200));
	auto key = std::make_tuple(target, from.value, to.value, unit_seconds);
	auto &cache = GetWholeOffsetsCache();
	{
		lock_guard<mutex> guard(cache.lock);
		auto entry = cache.checks.find(key);
		if (entry != cache.checks.end()) {
			return entry->second;
		}
	}
	// not under the lock: the check runs a query
	auto result = CheckWholeOffsets(context, target, from, to, unit_seconds);
	lock_guard<mutex> guard(cache.lock);
	if (cache.checks.size() >= WholeOffsetsCache::MAX_ENTRIES) {
		cache.checks.clear();
	}
	cache.checks[key] = result;
	return result;
}

//! The instants the bounds of `range` (null: no range) allow: a missing bound, or one that is NULL, infinite or cannot
//! be evaluated when planning (a parameter), is not known
SemanticInstantRange EvaluateTimeRange(ClientContext &context, optional_ptr<const SemanticTimeRange> range) {
	SemanticInstantRange result;
	if (!range) {
		return result;
	}
	try {
		if (range->lower) {
			result.from = EvaluateInstant(context, *range->lower->value, result.from);
		}
		if (range->upper) {
			result.to = EvaluateInstant(context, *range->upper->value, result.to);
		}
	} catch (std::bad_alloc &) {
		throw;
	} catch (std::exception &ex) {
		if (EndsQuery(ErrorData(ex))) {
			throw;
		}
		// a bound that cannot be evaluated when planning (a parameter): not known
		return SemanticInstantRange();
	}
	return result;
}

//! `expanded` as a coarser bucket of `bucket` (SemanticStoredTimes::Coarsen), over the instants `instants` (evaluated
//! only for a coarser bucket of its column), or null
unique_ptr<ParsedExpression> CoarsenBucket(ClientContext &context, const ParsedExpression &expanded,
                                           const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> bucket_value,
                                           const std::function<SemanticInstantRange()> &instants) {
	D_ASSERT(bucket.Coarsens());
	// in the gregorian calendar only: another one would read the start of a bucket, timezone('UTC', h), as a date of
	// its own
	auto calendar = GetSessionTimeSetting(context).calendar;
	if (!(calendar.empty() || StringUtil::CIEquals(calendar, "gregorian"))) {
		return nullptr;
	}
	string zone;
	if (!IsCoarseBucket(expanded, *bucket.ts, zone)) {
		return nullptr;
	}
	auto read = instants();
	if (!SemanticWholeOffsets(context, zone, read.from, read.to, bucket.UnitSeconds())) {
		return nullptr;
	}
	return Substitute(expanded, *bucket.ts, *BucketStart(bucket, std::move(bucket_value)));
}

} // namespace

bool SemanticTimeBucket::IsUtc() const {
	return StringUtil::CIEquals(zone, "UTC");
}

bool SemanticTimeBucket::Coarsens() const {
	return IsUtc() && unit <= SemanticBucketUnit::HOUR;
}

const char *SemanticTimeBucket::UnitName() const {
	return BucketUnitName(unit);
}

int64_t SemanticTimeBucket::UnitSeconds() const {
	switch (unit) {
	case SemanticBucketUnit::MINUTE:
		return Interval::SECS_PER_MINUTE;
	case SemanticBucketUnit::HOUR:
		return Interval::SECS_PER_HOUR;
	case SemanticBucketUnit::DAY:
		return Interval::SECS_PER_DAY;
	}
	throw InternalException("unknown time bucket unit");
}

unique_ptr<SemanticTimeBucket> RecognizeTimeBucket(const SemanticModel &model, const ParsedExpression &expanded,
                                                   idx_t dimension) {
	auto trunc = PlainCall(expanded, "date_trunc", 2);
	if (!trunc) {
		return nullptr;
	}
	SemanticBucketUnit unit;
	auto zoned = PlainCall(Argument(*trunc, 1), "timezone", 2);
	if (!ParseBucketUnit(StringConstant(Argument(*trunc, 0)), unit) || !zoned) {
		return nullptr;
	}
	auto zone = StringConstant(Argument(*zoned, 0));
	auto &ts = Argument(*zoned, 1);
	auto ref = SemanticMarkers::Classify(ts);
	if (zone.empty() || !ref.Is(SemanticRefKind::COLUMN)) {
		return nullptr;
	}
	auto &table = model.tables[ref.index];
	auto column = table.columns.find(ref.column);
	if (column == table.columns.end() || table.column_types[column->second] != LogicalType::TIMESTAMP_TZ) {
		return nullptr;
	}
	auto result = make_uniq<SemanticTimeBucket>();
	result->dimension = dimension;
	result->ts = ts.Copy();
	result->unit = unit;
	result->zone = std::move(zone);
	return result;
}

unique_ptr<ParsedExpression> WholeBucketFilter(const SemanticTimeRange &range,
                                               unique_ptr<ParsedExpression> bucket_value) {
	auto &bucket = *range.bucket;
	vector<unique_ptr<ParsedExpression>> conditions;
	conditions.push_back(Compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                             BucketStart(bucket, bucket_value->Copy()), WholeBucketsStart(range)));
	conditions.push_back(Compare(ExpressionType::COMPARE_LESSTHANOREQUALTO, BucketEnd(bucket, bucket_value->Copy()),
	                             WholeBucketsEnd(range)));
	// the bucket of an infinite instant is that instant: C1 / C2 do not exclude it from an infinite bound
	if (range.lower) {
		conditions.push_back(Satisfies(*range.lower, BucketStart(bucket, bucket_value->Copy())));
	}
	if (range.upper) {
		conditions.push_back(Satisfies(
		    *range.upper, BinaryOperator("-", BucketEnd(bucket, bucket_value->Copy()), UnitInterval("microsecond"))));
	}
	// the same bounds on the bucket column itself, compared with constants, so that they are pushed into its scan:
	// h >= timezone('UTC', C1) and h + 1 <unit> <= timezone('UTC', C2). The bucket is a UTC one: only those answer
	// range filters
	D_ASSERT(bucket.IsUtc());
	if (range.lower) {
		conditions.push_back(Compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, bucket_value->Copy(),
		                             InZone(bucket, WholeBucketsStart(range))));
	}
	if (range.upper) {
		conditions.push_back(
		    Compare(ExpressionType::COMPARE_LESSTHANOREQUALTO, std::move(bucket_value),
		            BinaryOperator("-", InZone(bucket, WholeBucketsEnd(range)), UnitInterval(bucket.UnitName()))));
	}
	return AndAll(std::move(conditions));
}

unique_ptr<ParsedExpression> EdgeFilter(const SemanticTimeRange &range, unique_ptr<ParsedExpression> ts,
                                        bool start_edge) {
	vector<unique_ptr<ParsedExpression>> conditions;
	if (range.lower) {
		conditions.push_back(Satisfies(*range.lower, ts->Copy()));
	}
	if (range.upper) {
		conditions.push_back(Satisfies(*range.upper, ts->Copy()));
	}
	if (start_edge) {
		conditions.push_back(Compare(ExpressionType::COMPARE_LESSTHAN, ts->Copy(), WholeBucketsStart(range)));
	} else {
		vector<unique_ptr<ParsedExpression>> ends;
		ends.push_back(WholeBucketsStart(range));
		ends.push_back(WholeBucketsEnd(range));
		conditions.push_back(
		    Compare(ExpressionType::COMPARE_GREATERTHANOREQUALTO, ts->Copy(), Call("greatest", std::move(ends))));
	}
	// an infinite instant is in a whole bucket (its own) whenever it is in the range
	conditions.push_back(Compare(ExpressionType::COMPARE_GREATERTHAN, ts->Copy(), Infinity(true)));
	conditions.push_back(Compare(ExpressionType::COMPARE_LESSTHAN, std::move(ts), Infinity(false)));
	return AndAll(std::move(conditions));
}

SemanticStoredTimes::SemanticStoredTimes(ClientContext &context, const vector<SemanticTimeBucket> &buckets, idx_t home,
                                         const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
                                         InstantsFunction stored_instants)
    : context(context), buckets(buckets), home(home), conjuncts(expanded_conjuncts),
      stored_instants(std::move(stored_instants)) {
}

unique_ptr<SemanticTimeRange>
SemanticStoredTimes::FindRange(const vector<const SemanticTimeBucket *> &candidates) const {
	if (candidates.empty() || conjuncts.empty()) {
		return nullptr;
	}
	auto result = FindTimeRange(conjuncts, candidates);
	if (result && HasVolatileBound(context, *result)) {
		return nullptr;
	}
	return result;
}

optional_ptr<const SemanticTimeRange> SemanticStoredTimes::Range() {
	if (!range_found) {
		range_found = true;
		vector<const SemanticTimeBucket *> candidates;
		for (auto &bucket : buckets) {
			if (bucket.IsUtc() && SemanticMarkers::Classify(*bucket.ts).index == home) {
				candidates.push_back(&bucket);
			}
		}
		range = FindRange(candidates);
	}
	return range.get();
}

SemanticInstantRange SemanticStoredTimes::Instants(const SemanticTimeBucket &bucket) {
	auto entry = instants.find(&bucket);
	if (entry != instants.end()) {
		return entry->second;
	}
	// those the conjuncts allow, and where they do not bound them, those of the rows read
	auto allowed = FindRange({&bucket});
	auto result = EvaluateTimeRange(context, allowed.get());
	if (!Value::IsFinite(result.from) || !Value::IsFinite(result.to)) {
		auto stored = stored_instants(bucket);
		result.from = Value::IsFinite(result.from) ? result.from : stored.from;
		result.to = Value::IsFinite(result.to) ? result.to : stored.to;
	}
	instants[&bucket] = result;
	return result;
}

unique_ptr<ParsedExpression> SemanticStoredTimes::Coarsen(const ParsedExpression &expanded,
                                                          const DimensionFunction &dimension) {
	for (auto &bucket : buckets) {
		if (!bucket.Coarsens()) {
			continue;
		}
		auto result =
		    CoarsenBucket(context, expanded, bucket, dimension(bucket.dimension), [&]() { return Instants(bucket); });
		if (result) {
			return result;
		}
	}
	return nullptr;
}

} // namespace duckdb
