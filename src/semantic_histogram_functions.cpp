#include "semantic_histogram_functions.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/map_vector.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/function/function_set.hpp"
#include "duckdb/function/scalar_function.hpp"

#include <algorithm>

namespace duckdb {

namespace {

//! A histogram keyed by the sort key bytes of its keys (ascending, NULLs last), so that iterating it yields the keys in
//! the order `histogram` outputs them
using SortKeyHistogram = map<string, uint64_t>;

//! The distinct keys of merged histograms, as sort key bytes: appended to a contiguous vector and deduplicated when it
//! fills up and when read, which is much cheaper than a node-based set when a group merges a few keys per row
class DistinctSortKeys {
public:
	void Add(const string_t &key) {
		if (keys.size() == keys.capacity() && keys.size() >= 64) {
			Deduplicate();
		}
		keys.emplace_back(key.GetData(), key.GetSize());
	}
	void Add(const DistinctSortKeys &other) {
		keys.insert(keys.end(), other.keys.begin(), other.keys.end());
		if (keys.size() >= 64) {
			Deduplicate();
		}
	}
	idx_t Count() {
		Deduplicate();
		return keys.size();
	}

private:
	void Deduplicate() {
		std::sort(keys.begin(), keys.end());
		keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	}

	vector<string> keys;
};

OrderModifiers HistogramKeyModifiers() {
	return OrderModifiers(OrderType::ASCENDING, OrderByNullType::NULLS_LAST);
}

//! The entries of a MAP(K, UBIGINT) vector, with the sort keys of its keys computed once for the whole vector
class HistogramInput {
public:
	explicit HistogramInput(const Vector &map_vector)
	    : sort_keys(LogicalType::BLOB, MaxValue<idx_t>(ListVector::GetListSize(map_vector), 1)) {
		map_vector.ToUnifiedFormat(map_format);
		entries = UnifiedVectorFormat::GetData<list_entry_t>(map_format);
		auto entry_count = ListVector::GetListSize(map_vector);
		if (entry_count == 0) {
			return;
		}
		CreateSortKeyHelpers::CreateSortKey(MapVector::GetKeys(map_vector), entry_count, HistogramKeyModifiers(),
		                                    sort_keys);
		sort_keys.Flatten();
		sort_key_data = FlatVector::GetData<string_t>(sort_keys);
		MapVector::GetValues(map_vector).ToUnifiedFormat(value_format);
		values = UnifiedVectorFormat::GetData<uint64_t>(value_format);
	}

	//! Whether the map at the row is not NULL
	bool IsValid(idx_t row) const {
		return map_format.validity.RowIsValid(map_format.sel->get_index(row));
	}

	//! Adds the entries of the (non-NULL) map at the row to the target
	void AddTo(idx_t row, SortKeyHistogram &target) const {
		auto &entry = entries[map_format.sel->get_index(row)];
		for (idx_t i = entry.offset; i < entry.offset + entry.length; i++) {
			auto value_idx = value_format.sel->get_index(i);
			if (!value_format.validity.RowIsValid(value_idx)) {
				continue;
			}
			auto &key = sort_key_data[i];
			auto &count = target[string(key.GetData(), key.GetSize())];
			if (count + values[value_idx] < count) {
				throw OutOfRangeException("__sv_histogram: a count overflows UBIGINT");
			}
			count += values[value_idx];
		}
	}

	//! Appends the keys of the entries of the (non-NULL) map at the row to the target, as AddTo would add them
	void AddKeysTo(idx_t row, DistinctSortKeys &target) const {
		auto &entry = entries[map_format.sel->get_index(row)];
		for (idx_t i = entry.offset; i < entry.offset + entry.length; i++) {
			if (!value_format.validity.RowIsValid(value_format.sel->get_index(i))) {
				continue;
			}
			auto &key = sort_key_data[i];
			target.Add(key);
		}
	}

private:
	UnifiedVectorFormat map_format;
	UnifiedVectorFormat value_format;
	const list_entry_t *entries = nullptr;
	const uint64_t *values = nullptr;
	Vector sort_keys;
	const string_t *sort_key_data = nullptr;
};

//! Writes the histograms into the MAP result vector, starting at its row `offset`; a null pointer is a NULL map
void WriteHistograms(Vector &result, const vector<const SortKeyHistogram *> &histograms, idx_t offset) {
	auto &validity = FlatVector::ValidityMutable(result);
	auto old_size = ListVector::GetListSize(result);
	idx_t new_entries = 0;
	for (auto histogram : histograms) {
		if (histogram) {
			new_entries += histogram->size();
		}
	}
	ListVector::Reserve(result, old_size + new_entries);
	auto &keys = MapVector::GetKeys(result);
	auto &counts = MapVector::GetValues(result);
	auto list_entries = FlatVector::GetDataMutable<list_entry_t>(result);
	auto count_data = FlatVector::GetDataMutable<uint64_t>(counts);

	idx_t current = old_size;
	for (idx_t i = 0; i < histograms.size(); i++) {
		auto row = offset + i;
		if (!histograms[i]) {
			validity.SetInvalid(row);
			continue;
		}
		list_entries[row].offset = current;
		for (auto &entry : *histograms[i]) {
			CreateSortKeyHelpers::DecodeSortKey(
			    string_t(entry.first.data(), UnsafeNumericCast<uint32_t>(entry.first.size())), keys, current,
			    HistogramKeyModifiers());
			count_data[current] = entry.second;
			current++;
		}
		list_entries[row].length = current - list_entries[row].offset;
	}
	ListVector::SetListSize(result, current);
	result.Verify();
}

//! The arguments must be MAPs with UBIGINT values (or NULL); returns the common map type
LogicalType BindHistogramArguments(const char *name, const vector<LogicalType> &argument_types) {
	LogicalType map_type = LogicalType::SQLNULL;
	for (auto &type : argument_types) {
		if (type.id() == LogicalTypeId::SQLNULL) {
			continue;
		}
		if (type.id() != LogicalTypeId::MAP || MapType::ValueType(type) != LogicalType::UBIGINT) {
			throw BinderException("%s expects a MAP(..., UBIGINT), not %s", name, type.ToString());
		}
		if (map_type.id() == LogicalTypeId::SQLNULL) {
			map_type = type;
		} else if (map_type != type) {
			throw BinderException("%s expects maps of the same type, got %s and %s", name, map_type.ToString(),
			                      type.ToString());
		}
	}
	if (map_type.id() == LogicalTypeId::SQLNULL) {
		throw BinderException("%s expects a MAP(..., UBIGINT)", name);
	}
	return map_type;
}

// ---------------------------------------------------------------------------------------------------------------
// __sv_histogram_merge
// ---------------------------------------------------------------------------------------------------------------

struct HistogramMergeState {
	//! NULL until a non-NULL map is seen
	SortKeyHistogram *histogram;
};

struct HistogramMergeOperation {
	template <class STATE>
	static void Destroy(STATE &state, AggregateInputData &) {
		delete state.histogram;
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.histogram) {
			return;
		}
		if (!target.histogram) {
			target.histogram = new SortKeyHistogram();
		}
		for (auto &entry : *source.histogram) {
			auto &count = (*target.histogram)[entry.first];
			if (count + entry.second < count) {
				throw OutOfRangeException("__sv_histogram_merge: a count overflows UBIGINT");
			}
			count += entry.second;
		}
	}
};

vector<LogicalType> ArgumentTypes(const vector<unique_ptr<Expression>> &arguments) {
	vector<LogicalType> types;
	for (auto &argument : arguments) {
		types.push_back(argument->GetReturnType());
	}
	return types;
}

unique_ptr<FunctionData> HistogramMergeBind(BindAggregateFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	auto map_type = BindHistogramArguments("__sv_histogram_merge", ArgumentTypes(input.GetArguments()));
	function.GetArguments()[0] = map_type;
	function.SetReturnType(map_type);
	return nullptr;
}

void HistogramMergeUpdate(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &state_vector, idx_t count) {
	D_ASSERT(input_count == 1);
	HistogramInput input(inputs[0]);
	auto states = state_vector.Values<HistogramMergeState *>();
	for (idx_t row = 0; row < count; row++) {
		if (!input.IsValid(row)) {
			continue;
		}
		auto &state = *states[row].GetValue();
		if (!state.histogram) {
			state.histogram = new SortKeyHistogram();
		}
		input.AddTo(row, *state.histogram);
	}
}

void HistogramMergeFinalize(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count,
                            idx_t offset) {
	auto states = state_vector.Values<HistogramMergeState *>();
	vector<const SortKeyHistogram *> histograms;
	histograms.reserve(count);
	for (idx_t i = 0; i < count; i++) {
		histograms.push_back(states[i].GetValue()->histogram);
	}
	WriteHistograms(result, histograms, offset);
}

AggregateFunction HistogramMergeFunction() {
	AggregateFunction function(
	    "__sv_histogram_merge", {}, LogicalTypeId::MAP, AggregateFunction::StateSize<HistogramMergeState>,
	    AggregateFunction::StateInitialize<HistogramMergeState, HistogramMergeOperation>, HistogramMergeUpdate,
	    AggregateFunction::StateCombine<HistogramMergeState, HistogramMergeOperation>, HistogramMergeFinalize, nullptr,
	    HistogramMergeBind, AggregateFunction::StateDestroy<HistogramMergeState, HistogramMergeOperation>);
	function.GetSignature().AddParameter("histogram", LogicalType::ANY);
	function.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	return function;
}

// ---------------------------------------------------------------------------------------------------------------
// __sv_histogram_distinct
// ---------------------------------------------------------------------------------------------------------------

//! The number of keys of the merged histograms: cardinality(__sv_histogram_merge(m)), without ordering the keys or
//! writing the merged map (the read of a stored count(DISTINCT x))
struct HistogramDistinctState {
	//! NULL until a non-NULL map is seen
	DistinctSortKeys *keys;
};

struct HistogramDistinctOperation {
	template <class STATE>
	static void Destroy(STATE &state, AggregateInputData &) {
		delete state.keys;
	}

	template <class STATE, class OP>
	static void Combine(const STATE &source, STATE &target, AggregateInputData &) {
		if (!source.keys) {
			return;
		}
		if (!target.keys) {
			target.keys = new DistinctSortKeys();
		}
		target.keys->Add(*source.keys);
	}
};

unique_ptr<FunctionData> HistogramDistinctBind(BindAggregateFunctionInput &input) {
	auto &function = input.GetBoundFunction();
	function.GetArguments()[0] = BindHistogramArguments("__sv_histogram_distinct", ArgumentTypes(input.GetArguments()));
	return nullptr;
}

void HistogramDistinctUpdate(Vector inputs[], AggregateInputData &, idx_t input_count, Vector &state_vector,
                             idx_t count) {
	D_ASSERT(input_count == 1);
	HistogramInput input(inputs[0]);
	auto states = state_vector.Values<HistogramDistinctState *>();
	for (idx_t row = 0; row < count; row++) {
		if (!input.IsValid(row)) {
			continue;
		}
		auto &state = *states[row].GetValue();
		if (!state.keys) {
			state.keys = new DistinctSortKeys();
		}
		input.AddKeysTo(row, *state.keys);
	}
}

void HistogramDistinctFinalize(Vector &state_vector, AggregateFinalizeInputData &, Vector &result, idx_t count,
                               idx_t offset) {
	auto states = state_vector.Values<HistogramDistinctState *>();
	auto data = FlatVector::GetDataMutable<int64_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	for (idx_t i = 0; i < count; i++) {
		auto keys = states[i].GetValue()->keys;
		if (!keys) {
			validity.SetInvalid(offset + i);
			continue;
		}
		data[offset + i] = UnsafeNumericCast<int64_t>(keys->Count());
	}
}

AggregateFunction HistogramDistinctFunction() {
	AggregateFunction function(
	    "__sv_histogram_distinct", {}, LogicalType::BIGINT, AggregateFunction::StateSize<HistogramDistinctState>,
	    AggregateFunction::StateInitialize<HistogramDistinctState, HistogramDistinctOperation>, HistogramDistinctUpdate,
	    AggregateFunction::StateCombine<HistogramDistinctState, HistogramDistinctOperation>, HistogramDistinctFinalize,
	    nullptr, HistogramDistinctBind,
	    AggregateFunction::StateDestroy<HistogramDistinctState, HistogramDistinctOperation>);
	function.GetSignature().AddParameter("histogram", LogicalType::ANY);
	function.SetOrderDependent(AggregateOrderDependent::NOT_ORDER_DEPENDENT);
	return function;
}

// ---------------------------------------------------------------------------------------------------------------
// __sv_histogram_add
// ---------------------------------------------------------------------------------------------------------------

void HistogramAddResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto &function = input.GetBoundFunction();
	auto map_type = BindHistogramArguments("__sv_histogram_add", input.GetArgumentTypes());
	// NULL operands are cast to the map type
	function.GetArguments()[0] = map_type;
	function.GetArguments()[1] = map_type;
	function.SetReturnType(map_type);
}

void HistogramAddExecute(DataChunk &args, ExpressionState &, Vector &result) {
	auto count = args.size();
	HistogramInput left(args.data[0]);
	HistogramInput right(args.data[1]);
	vector<SortKeyHistogram> sums(count);
	vector<const SortKeyHistogram *> histograms(count, nullptr);
	for (idx_t row = 0; row < count; row++) {
		bool left_valid = left.IsValid(row);
		bool right_valid = right.IsValid(row);
		if (!left_valid && !right_valid) {
			continue;
		}
		if (left_valid) {
			left.AddTo(row, sums[row]);
		}
		if (right_valid) {
			right.AddTo(row, sums[row]);
		}
		histograms[row] = &sums[row];
	}
	result.SetVectorType(VectorType::FLAT_VECTOR);
	WriteHistograms(result, histograms, 0);
}

ScalarFunction HistogramAddFunction() {
	ScalarFunction function("__sv_histogram_add",
	                        {FunctionParameter("left", LogicalType::ANY), FunctionParameter("right", LogicalType::ANY)},
	                        LogicalType::ANY, HistogramAddExecute);
	function.SetResolveTypesCallback(HistogramAddResolveTypes);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetFallible();
	return function;
}

} // namespace

void RegisterSemanticHistogramFunctions(ExtensionLoader &loader) {
	loader.RegisterFunction(HistogramMergeFunction());
	loader.RegisterFunction(HistogramDistinctFunction());
	loader.RegisterFunction(HistogramAddFunction());
}

} // namespace duckdb
