#include "semantic_time_buckets.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/expression/between_expression.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "semantic_ast_helpers.hpp"
#include "semantic_markers.hpp"
#include "semantic_model.hpp"

namespace duckdb {

namespace {

//! `expr` when it is a plain call name(<arguments>) (no DISTINCT, FILTER or ORDER BY), else null
optional_ptr<const FunctionExpression> PlainCall(const ParsedExpression &expr, const char *name, idx_t arguments) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	auto &function = expr.Cast<FunctionExpression>();
	if (function.IsOperator() || function.Distinct() || function.Filter() ||
	    (function.OrderBy() && !function.OrderBy()->orders.empty()) || ArgumentCount(function) != arguments ||
	    !StringUtil::CIEquals(function.FunctionName().GetIdentifierName(), name)) {
		return nullptr;
	}
	return &function;
}

//! The string value of constant `expr`, or empty
string StringConstant(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return string();
	}
	auto value = ConstantValue(expr);
	return value.type().id() == LogicalTypeId::VARCHAR && !value.IsNull() ? StringValue::Get(value) : string();
}

//! The finer the unit, the lower
idx_t UnitRank(const string &unit) {
	return unit == "minute" ? 0 : unit == "hour" ? 1 : 2;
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

unique_ptr<ParsedExpression> Binary(const string &op, unique_ptr<ParsedExpression> left,
                                    unique_ptr<ParsedExpression> right) {
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(std::move(left));
	children.push_back(std::move(right));
	return Call(op, std::move(children), true);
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
	children.push_back(StringLiteral(bucket.unit));
	children.push_back(InZone(bucket, std::move(t)));
	return Call("date_trunc", std::move(children));
}

//! The first instant of bucket `h`
unique_ptr<ParsedExpression> BucketStart(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> h) {
	return InZone(bucket, std::move(h));
}

//! The first instant after bucket `h`
unique_ptr<ParsedExpression> BucketEnd(const SemanticTimeBucket &bucket, unique_ptr<ParsedExpression> h) {
	return InZone(bucket, Binary("+", std::move(h), UnitInterval(bucket.unit)));
}

//! The bound's value as an instant (as the comparison with the column casts it)
unique_ptr<ParsedExpression> Instant(const SemanticRangeBound &bound) {
	return make_uniq<CastExpression>(LogicalType::TIMESTAMP_TZ, bound.value->Copy());
}

//! P(value): value <comparison> bound
unique_ptr<ParsedExpression> Satisfies(const SemanticRangeBound &bound, unique_ptr<ParsedExpression> value) {
	return Compare(bound.comparison, std::move(value), bound.value->Copy());
}

//! CASE WHEN condition THEN then ELSE otherwise END
unique_ptr<ParsedExpression> Case(unique_ptr<ParsedExpression> condition, unique_ptr<ParsedExpression> then,
                                  unique_ptr<ParsedExpression> otherwise) {
	auto result = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(condition);
	check.then_expr = std::move(then);
	result->CaseChecksMutable().push_back(std::move(check));
	result->ElseMutable() = std::move(otherwise);
	return std::move(result);
}

unique_ptr<ParsedExpression> Infinity(bool negative) {
	return ConstantExpression::FromValue(
	    Value::TIMESTAMPTZ(negative ? timestamp_tz_t::ninfinity() : timestamp_tz_t::infinity()));
}

} // namespace

unique_ptr<SemanticTimeBucket> RecognizeTimeBucket(const SemanticModel &model, const ParsedExpression &expanded,
                                                   idx_t dimension) {
	auto trunc = PlainCall(expanded, "date_trunc", 2);
	if (!trunc) {
		return nullptr;
	}
	auto unit = StringUtil::Lower(StringConstant(Argument(*trunc, 0)));
	auto zoned = PlainCall(Argument(*trunc, 1), "timezone", 2);
	if ((unit != "minute" && unit != "hour" && unit != "day") || !zoned) {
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
	result->unit = std::move(unit);
	result->zone = std::move(zone);
	return result;
}

unique_ptr<SemanticTimeRange> FindTimeRange(const SemanticModel &model,
                                            const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts,
                                            const vector<unique_ptr<SemanticTimeBucket>> &buckets) {
	vector<const SemanticTimeBucket *> ordered;
	for (auto &bucket : buckets) {
		ordered.push_back(bucket.get());
	}
	// the finest bucket of a column first: its partial buckets at the edges have the fewest rows
	std::stable_sort(ordered.begin(), ordered.end(), [](const SemanticTimeBucket *a, const SemanticTimeBucket *b) {
		return UnitRank(a->unit) < UnitRank(b->unit);
	});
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

unique_ptr<ParsedExpression> WholeBucketsEnd(const SemanticTimeRange &range) {
	if (!range.upper) {
		return Infinity(false);
	}
	auto &bucket = *range.bucket;
	auto &upper = *range.upper;
	auto next = [&]() {
		return BucketEnd(bucket, BucketOf(bucket, Instant(upper)));
	};
	auto last_instant = Binary("-", next(), UnitInterval("microsecond"));
	return Case(Satisfies(upper, std::move(last_instant)), next(),
	            BucketStart(bucket, BucketOf(bucket, Instant(upper))));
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
		    *range.upper, Binary("-", BucketEnd(bucket, std::move(bucket_value)), UnitInterval("microsecond"))));
	}
	return AndAll(std::move(conditions));
}

bool HasVolatileBound(ClientContext &context, const SemanticTimeRange &range) {
	for (auto *bound : {range.lower.get(), range.upper.get()}) {
		if (bound && IsVolatile(context, *bound->value)) {
			return true;
		}
	}
	return false;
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

} // namespace duckdb
