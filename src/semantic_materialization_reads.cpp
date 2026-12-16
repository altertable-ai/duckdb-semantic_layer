//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_materialization_reads.cpp
//
// Queries reading materializations: which stored block answers a block of a
// query or a child aggregation, and the expressions computing the query's
// dimensions and filter from the stored rows, with the logical tables joined
// back to them.
//
//===----------------------------------------------------------------------===//

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "semantic_ast_helpers.hpp"
#include "semantic_catalog_lookup.hpp"
#include "semantic_expression_compiler.hpp"
#include "semantic_markers.hpp"
#include "semantic_materialization.hpp"
#include "semantic_materialization_internal.hpp"
#include "semantic_time_buckets.hpp"
#include "semantic_time_spine.hpp"

namespace duckdb {

namespace {

constexpr const char *MATERIALIZATION_ALIAS = "__sv_mat";

//! Whether row-level `expr` reads the time spine
bool ReadsTimeSpine(const SemanticModel &model, const ParsedExpression &expr) {
	auto ref = SemanticMarkers::Classify(expr);
	if (ref.Is(SemanticRefKind::COLUMN)) {
		return model.IsTimeSpine(ref.index);
	}
	if (ref.Is(SemanticRefKind::MEMBER)) {
		auto &member = model.members[ref.index];
		return model.IsTimeSpine(member.table) || ReadsTimeSpine(model, *member.resolved);
	}
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { found = found || ReadsTimeSpine(model, child); });
	return found;
}

//! Whether the rows of `table` reach the time spine through the same TIME as the rows of `block`
bool SharesBlockTime(const SemanticModel &model, idx_t table, const SemanticBlockKey &block) {
	if (!model.Reaches(block.home, model.time_spine.GetIndex())) {
		return false;
	}
	auto own = model.TimeEdge(table);
	auto rows = model.TimeEdge(block.home, block.using_relationships);
	return own.relationship == rows.relationship && own.reversed == rows.reversed;
}

//! `expr` with its row-level members replaced by their definitions, so that a dimension computed from stored ones
//! (o.yr AS YEAR(metric_time.day), metric_time.month) is recognized. A member reading another TIME than the rows of
//! `block` (SemanticModel::TimeReader) stays a member.
unique_ptr<ParsedExpression> ExpandMembers(const SemanticModel &model, const ParsedExpression &expr,
                                           const SemanticBlockKey &block) {
	auto ref = SemanticMarkers::Classify(expr);
	if (ref.Is(SemanticRefKind::MEMBER)) {
		auto &member = model.members[ref.index];
		if (!member.IsRowLevel() || (!model.IsTimeSpine(member.table) && ReadsTimeSpine(model, *member.resolved) &&
		                             !SharesBlockTime(model, member.table, block))) {
			return expr.Copy();
		}
		auto result = ExpandMembers(model, *member.resolved, block);
		result->SetAlias(expr.GetAlias());
		return result;
	}
	if (!ref.Is(SemanticRefKind::NONE) || expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		return expr.Copy();
	}
	auto result = expr.Copy();
	ParsedExpressionIterator::EnumerateChildren(
	    *result, [&](unique_ptr<ParsedExpression> &child) { child = ExpandMembers(model, *child, block); });
	return result;
}

//! The stored dimensions of a materialization as `block` reads them (with expanded members, see ExpandMembers)
using SemanticStoredDimensions = shared_ptr<const vector<unique_ptr<ParsedExpression>>>;

SemanticStoredDimensions StoredDimensions(const SemanticModel &model, const SemanticMaterialization &materialization,
                                          const SemanticBlockKey &block) {
	auto result = make_shared_ptr<vector<unique_ptr<ParsedExpression>>>();
	for (idx_t d = 0; d < materialization.dimension_count; d++) {
		result->push_back(ExpandMembers(model, *materialization.spec.items[d].resolved, block));
	}
	return std::move(result);
}

//! The conjuncts of a query's WHERE (none without one), and the same with their members expanded (ExpandMembers): split
//! once per query block, for the range filters of the stored blocks it may read
struct QueryConjuncts {
	QueryConjuncts(const SemanticModel &model, optional_ptr<const ParsedExpression> where,
	               const SemanticBlockKey &block) {
		if (!where) {
			return;
		}
		SplitConjuncts(*where, conjuncts);
		for (auto *conjunct : conjuncts) {
			expanded.push_back(ExpandMembers(model, *conjunct, block));
		}
	}

	vector<const ParsedExpression *> conjuncts;
	vector<unique_ptr<ParsedExpression>> expanded;
};

//! The instants [min, max] the statistics of column `column` of table catalog.schema.table bound, or not known (no
//! such table or statistics, or an infinite value)
SemanticInstantRange ColumnInstants(ClientContext &context, const string &catalog, const string &schema,
                                    const string &table, const string &column) {
	SemanticInstantRange result;
	auto entry = LookupCatalogEntry(context, CatalogType::TABLE_ENTRY, catalog, schema, table);
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return result;
	}
	auto &table_entry = entry->Cast<TableCatalogEntry>();
	if (!table_entry.ColumnExists(Identifier(column))) {
		return result;
	}
	auto stats = table_entry.GetStatistics(context, table_entry.GetColumn(Identifier(column)).Logical().index);
	if (!stats || stats->GetStatsType() != StatisticsType::NUMERIC_STATS || !NumericStats::HasMinMax(*stats)) {
		return result;
	}
	timestamp_t min(NumericStats::Min(*stats).GetValueUnsafe<int64_t>());
	timestamp_t max(NumericStats::Max(*stats).GetValueUnsafe<int64_t>());
	if (Value::IsFinite(min) && Value::IsFinite(max)) {
		result.from = min;
		result.to = max;
	}
	return result;
}

//! Copies `expr`, rewriting each child with `rewrite`; null when one cannot be rewritten
template <class FUNC>
unique_ptr<ParsedExpression> RewriteChildren(const ParsedExpression &expr, FUNC rewrite) {
	auto result = expr.Copy();
	bool failed = false;
	ParsedExpressionIterator::EnumerateChildren(*result, [&](unique_ptr<ParsedExpression> &child) {
		if (failed) {
			return;
		}
		auto rewritten = rewrite(*child);
		if (!rewritten) {
			failed = true;
			return;
		}
		rewritten->SetAlias(child->GetAlias());
		child = std::move(rewritten);
	});
	return failed ? nullptr : std::move(result);
}

//! The rows of a stored block as a query reads them: its dimension columns (<alias>.__sv_d<i>), and the logical tables
//! joined back to them. A table is joined back through the first relationship on its path from the block's home table
//! whose key the stored rows can compute: the expressions reading it are compiled in a join scope rooted at the
//! referenced table, LEFT JOINed (many-to-one, so no stored row is repeated) on that key. Buckets of other zones
//! coarser than a stored time bucket are computed from it (SemanticStoredTimes::Coarsen).
class StoredBlockScope {
public:
	StoredBlockScope(const SemanticModel &model, SemanticStoredDimensions stored, SemanticStoredTimes &times,
	                 const SemanticBlockKey &block, string alias, SemanticExpressionCompiler &compiler,
	                 SemanticAliasGenerator &aliases)
	    : model(model), stored(std::move(stored)), times(times), block(block), alias(std::move(alias)),
	      compiler(compiler), aliases(aliases) {
	}

	//! Row-level `expr` (resolved) over the stored rows, or null when they cannot compute it. The stored dimensions
	//! alone are preferred to the tables joined back.
	unique_ptr<ParsedExpression> Rewrite(const ParsedExpression &expr) {
		auto expanded = ExpandMembers(model, expr, block);
		auto result = RewriteNode(expr, *expanded, false);
		return result ? std::move(result) : RewriteNode(expr, *expanded, true);
	}

	//! Rewrites the grouping expressions of a read (its dimensions or keys) into `result`, recording the stored
	//! dimensions they group by; false when one cannot be computed
	bool RewriteGrouping(const vector<const ParsedExpression *> &exprs, vector<unique_ptr<ParsedExpression>> &result) {
		for (auto *expr : exprs) {
			auto rewritten = Rewrite(*expr);
			if (!rewritten) {
				return false;
			}
			for (idx_t d = 0; d < stored->size(); d++) {
				if (rewritten->Equals(*Dimension(d))) {
					grouped.insert(d);
				}
			}
			result.push_back(std::move(rewritten));
		}
		return true;
	}

	//! Whether `atoms` can be aggregated from the stored groups: grouped as stored, or rolled up by merging states
	bool Aggregates(const vector<const SemanticMaterializedAtom *> &atoms) const {
		if (grouped.size() == stored->size()) {
			return true;
		}
		for (auto *atom : atoms) {
			if (!SemanticAggregateKindMerges(atom->kind)) {
				return false;
			}
		}
		return true;
	}

	//! The FROM clause: `rows` (the stored rows) joined with the tables joined back
	unique_ptr<TableRef> BuildFrom(unique_ptr<TableRef> rows) {
		rows->alias = Identifier(alias);
		auto result = std::move(rows);
		for (auto &join : joins) {
			auto &rel = model.relationships[join->relationship];
			auto target = join->scope->Ensure(rel.to_table);
			vector<unique_ptr<ParsedExpression>> conditions;
			for (idx_t c = 0; c < rel.to_columns.size(); c++) {
				conditions.push_back(Compare(ExpressionType::COMPARE_EQUAL, ColumnRef(rel.to_columns[c], target),
				                             join->keys[c]->Copy()));
			}
			auto ref = make_uniq<JoinRef>(JoinRefType::REGULAR);
			ref->type = JoinType::LEFT;
			ref->left = std::move(result);
			ref->right = join->scope->BuildFrom();
			ref->condition = AndAll(std::move(conditions));
			result = std::move(ref);
		}
		return result;
	}

	const string &Alias() const {
		return alias;
	}

private:
	struct JoinBack {
		idx_t relationship;
		//! The relationship's key over the stored rows (and earlier join-backs)
		vector<unique_ptr<ParsedExpression>> keys;
		unique_ptr<SemanticJoinScope> scope;
	};

	unique_ptr<ParsedExpression> Dimension(idx_t d) const {
		return ColumnRef(SemanticDimensionColumn(d), alias);
	}

	//! `expr` over the stored dimensions (and, with `join`, the tables joined back), or null. `expanded` is `expr`
	//! with its members expanded (ExpandMembers), compared with the stored dimensions node by node; a node they do not
	//! compute may be a coarser bucket of a stored time bucket.
	unique_ptr<ParsedExpression> RewriteNode(const ParsedExpression &expr, const ParsedExpression &expanded,
	                                         bool join) {
		auto result = RewriteStoredNode(expr, expanded, join);
		if (!result) {
			result = Coarsen(expanded);
			if (result) {
				result->SetAlias(expr.GetAlias());
			}
		}
		return result;
	}

	unique_ptr<ParsedExpression> RewriteStoredNode(const ParsedExpression &expr, const ParsedExpression &expanded,
	                                               bool join) {
		for (idx_t d = 0; d < stored->size(); d++) {
			if (expanded.Equals(*(*stored)[d])) {
				return Dimension(d);
			}
		}
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			return nullptr;
		}
		auto ref = SemanticMarkers::Classify(expr);
		if (ref.Is(SemanticRefKind::NONE) && expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
		    compiler.IsAggregate(expr)) {
			// an aggregating dimension, expanded: not a value of a stored row (it is read joined back, as a child
			// aggregate)
			return nullptr;
		}
		if (ref.Is(SemanticRefKind::NONE)) {
			// ExpandMembers copies the node: its children are those of `expanded`, in the same order
			vector<reference<const ParsedExpression>> expanded_children;
			ParsedExpressionIterator::EnumerateChildren(
			    expanded, [&](const ParsedExpression &child) { expanded_children.push_back(child); });
			idx_t next = 0;
			return RewriteChildren(expr, [&](const ParsedExpression &child) {
				return RewriteNode(child, expanded_children[next++].get(), join);
			});
		}
		bool row_member = ref.Is(SemanticRefKind::MEMBER) && model.members[ref.index].IsRowLevel();
		if (!ref.Is(SemanticRefKind::COLUMN) && !row_member) {
			return nullptr;
		}
		// the time spine is never joined back: its dimensions are computed from the stored days
		auto table = row_member ? model.members[ref.index].table : ref.index;
		if (join && !model.IsTimeSpine(table)) {
			auto joined = JoinedValue(expr, table);
			if (joined) {
				return joined;
			}
		}
		// a member ExpandMembers keeps (it reads another TIME than the stored rows) is only read joined back
		if (!row_member || SemanticMarkers::Classify(expanded).Is(SemanticRefKind::MEMBER)) {
			return nullptr;
		}
		auto result = RewriteNode(*model.members[ref.index].resolved, expanded, join);
		if (result) {
			result->SetAlias(expr.GetAlias());
		}
		return result;
	}

	//! `expanded` as a coarser bucket of a stored time bucket, or null. The time spine's day is that of the TIME of the
	//! block's rows (the rows reading another TIME keep their member, see ExpandMembers).
	unique_ptr<ParsedExpression> Coarsen(const ParsedExpression &expanded) {
		auto ref = SemanticMarkers::Classify(expanded);
		unique_ptr<ParsedExpression> spine_day;
		if (ref.Is(SemanticRefKind::COLUMN) && model.IsTimeSpine(ref.index)) {
			spine_day = TimeSpineDay();
			if (!spine_day) {
				return nullptr;
			}
		}
		return times.Coarsen(spine_day ? *spine_day : expanded, [&](idx_t dimension) { return Dimension(dimension); });
	}

	//! The time spine's day of the block's rows, from the column of their TIME; null when they do not reach the spine
	unique_ptr<ParsedExpression> TimeSpineDay() const {
		if (model.IsTimeSpine(block.home) || !model.Reaches(block.home, model.time_spine.GetIndex())) {
			return nullptr;
		}
		auto &rel = model.relationships[model.TimeEdge(block.home, block.using_relationships).relationship];
		auto &table = model.tables[rel.from_table];
		auto &column = rel.from_columns[0];
		return SemanticTimeSpineDay(SemanticMarkers::Column(rel.from_table, column),
		                            table.column_types[table.columns.at(column)]);
	}

	//! `expr`, a column or row-level member of `table`, compiled in the scope of `table` joined back; or null
	unique_ptr<ParsedExpression> JoinedValue(const ParsedExpression &expr, idx_t table) {
		if (table == block.home || !model.Reaches(block.home, table)) {
			return nullptr;
		}
		auto join = JoinBackTo(table);
		if (!join) {
			return nullptr;
		}
		auto result = compiler.Row(expr, *join->scope, DConstants::INVALID_INDEX, "Invalid dimension");
		result->SetAlias(expr.GetAlias());
		return result;
	}

	//! The join-back reading `table`: through the first joinable relationship of its path, or null
	optional_ptr<JoinBack> JoinBackTo(idx_t table) {
		vector<SemanticEdge> path;
		if (model.TryPath(block.home, table, block.using_relationships, path) != SemanticPathResult::FOUND) {
			return nullptr;
		}
		for (idx_t e = 0; e < path.size(); e++) {
			auto &edge = path[e];
			auto &rel = model.relationships[edge.relationship];
			if (!rel.IsEquiJoin() || model.IsTimeSpine(edge.target)) {
				return nullptr;
			}
			if (edge.reversed) {
				continue;
			}
			// the joined back scope reads `table` through the rest of the path
			vector<SemanticEdge> rest;
			if (model.TryPath(rel.to_table, table, block.using_relationships, rest) != SemanticPathResult::FOUND ||
			    !std::equal(rest.begin(), rest.end(), path.begin() + NumericCast<int64_t>(e + 1), path.end(),
			                [](const SemanticEdge &a, const SemanticEdge &b) {
				                return a.relationship == b.relationship && a.reversed == b.reversed;
			                })) {
				return nullptr;
			}
			auto join = JoinBackThrough(edge.relationship);
			if (join) {
				return join;
			}
		}
		return nullptr;
	}

	optional_ptr<JoinBack> JoinBackThrough(idx_t relationship) {
		auto attempt = attempted.find(relationship);
		if (attempt != attempted.end()) {
			return attempt->second;
		}
		// also stops a key that would need its own join (rejected when the model is built)
		attempted[relationship] = nullptr;
		auto &rel = model.relationships[relationship];
		// the referencing key, else the referenced one when it is stored (NULL for rows without a referenced row, which
		// the join leaves NULL too)
		auto keys = RewriteKey(rel, false);
		if (keys.empty()) {
			keys = RewriteKey(rel, true);
		}
		if (keys.empty()) {
			return nullptr;
		}
		auto join = make_uniq<JoinBack>();
		join->relationship = relationship;
		join->keys = std::move(keys);
		join->scope = make_uniq<SemanticJoinScope>(model, aliases, rel.to_table, block.using_relationships,
		                                           aliases.NestedPrefix());
		joins.push_back(std::move(join));
		attempted[relationship] = joins.back().get();
		return joins.back().get();
	}

	//! The key of `rel` (its referencing or `referenced` side) over the stored rows, or empty. The join-backs it
	//! needs are kept only when every column of the key is computed.
	vector<unique_ptr<ParsedExpression>> RewriteKey(const SemanticRelationship &rel, bool referenced) {
		auto joined = joins.size();
		auto tried = attempted;
		vector<unique_ptr<ParsedExpression>> result;
		for (idx_t c = 0; c < rel.from_columns.size(); c++) {
			auto key = referenced ? SemanticMarkers::Column(rel.to_table, rel.to_columns[c]) : rel.ReferencingKey(c);
			auto rewritten = Rewrite(*key);
			if (!rewritten) {
				joins.erase(joins.begin() + NumericCast<int64_t>(joined), joins.end());
				attempted = std::move(tried);
				return {};
			}
			result.push_back(std::move(rewritten));
		}
		return result;
	}

	const SemanticModel &model;
	SemanticStoredDimensions stored;
	SemanticStoredTimes &times;
	SemanticBlockKey block;
	string alias;
	SemanticExpressionCompiler &compiler;
	SemanticAliasGenerator &aliases;
	//! The stored dimensions the grouping expressions are (RewriteGrouping)
	set<idx_t> grouped;
	//! Join-backs in join order (a key reads the earlier ones)
	vector<unique_ptr<JoinBack>> joins;
	map<idx_t, optional_ptr<JoinBack>> attempted;
};

//! Logical tables of the state query of the rows inserted into `home` since a materialization's snapshot
class InsertedRowSources : public SemanticTableSources {
public:
	InsertedRowSources(const SemanticModel &model, idx_t home, const SemanticMaterializationTail &tail)
	    : model(model), home(home), tail(tail) {
	}

	unique_ptr<TableRef> Source(idx_t table) const override {
		if (table != home) {
			return model.tables[table].source->Copy();
		}
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(ConstantExpression::FromValue(Value(tail.source.catalog)));
		children.push_back(ConstantExpression::FromValue(Value(tail.source.schema)));
		children.push_back(ConstantExpression::FromValue(Value(tail.source.table)));
		children.push_back(ConstantExpression::FromValue(Value::BIGINT(NumericCast<int64_t>(tail.from + 1))));
		children.push_back(ConstantExpression::FromValue(Value::BIGINT(NumericCast<int64_t>(tail.to))));
		auto ref = make_uniq<TableFunctionRef>();
		ref->function = make_uniq<FunctionExpression>(Identifier("ducklake_table_insertions"), std::move(children));
		return std::move(ref);
	}

private:
	const SemanticModel &model;
	idx_t home;
	const SemanticMaterializationTail &tail;
};

//! Whether a stored atom computes child aggregation `atom`: the same aggregate over the same rows. The row context
//! (SemanticMetricContext::table) only matters to nested aggregations, which child reads exclude.
bool StoresChildAggregate(const SemanticAtom &stored, const SemanticAtom &atom) {
	auto plain = [](const SemanticAtom &a) {
		return a.context.non_additive_member == DConstants::INVALID_INDEX && a.context.offsets.empty() &&
		       a.context.cumulative == DConstants::INVALID_INDEX && a.row_filters.empty();
	};
	return stored.home == atom.home && plain(stored) && plain(atom) &&
	       stored.context.using_relationships == atom.context.using_relationships &&
	       stored.aggregate->Equals(*atom.aggregate);
}

//! A stored block able to answer a read, before its rows are known to be fresh
struct StoredRead {
	//! The stored time buckets as the query reads them (the scope's)
	unique_ptr<SemanticStoredTimes> times;
	unique_ptr<StoredBlockScope> scope;
	unique_ptr<SemanticMaterializedRead> read;
	//! The range filter of the query read at a stored time bucket (the whole buckets from the stored rows, the partial
	//! ones from the sources), or null
	optional_ptr<const SemanticTimeRange> range;
	//! Whether it derives an aggregate the block does not store (DerivedDistinctCount)
	bool derives = false;
};

//! Reads the conjuncts as a range filter on a column of the home table of `stored` at a stored UTC bucket of it, the
//! other conjuncts rewritten over the stored rows into result.read->where; false (leaving `result` unchanged) when
//! they are not one. The stored rows and the edges are rolled up together, so every stored atom must merge. Buckets
//! of other zones are not read: their hours are not always contiguous instants (when clocks go back, the repeated
//! hour starts before timezone(zone, h)).
bool ReadRange(const QueryConjuncts &where, const vector<const SemanticMaterializedAtom *> &stored_atoms,
               StoredRead &result) {
	if (!std::all_of(stored_atoms.begin(), stored_atoms.end(),
	                 [](const SemanticMaterializedAtom *atom) { return SemanticAggregateKindMerges(atom->kind); })) {
		return false;
	}
	auto range = result.times->Range();
	if (!range) {
		return false;
	}
	vector<unique_ptr<ParsedExpression>> rest;
	for (idx_t c = 0; c < where.conjuncts.size(); c++) {
		if (range->conjuncts.count(c)) {
			continue;
		}
		auto rewritten = result.scope->Rewrite(*where.conjuncts[c]);
		if (!rewritten) {
			return false;
		}
		rest.push_back(std::move(rewritten));
	}
	result.read->where = AndAll(std::move(rest));
	result.range = range;
	return true;
}

//! The stored atom of `block` computing `atom` (`stores(stored, atom)`), or null when none is stored
template <class FUNC>
const SemanticMaterializedAtom *StoredAtom(const SemanticMaterializedBlock &block, const SemanticAtom &atom,
                                           FUNC stores) {
	auto found = std::find_if(block.atoms.begin(), block.atoms.end(),
	                          [&](const SemanticMaterializedAtom &candidate) { return stores(candidate.atom, atom); });
	return found == block.atoms.end() ? nullptr : &*found;
}

//! The read aggregate of `atom`, `count(DISTINCT k) [FILTER (f)]`, over the stored rows: `k` and `f` are functions of
//! a stored group's dimensions (possibly through tables joined back), so every row of a group has the same values and
//! counting the distinct ones of the groups is exact. Null when `atom` is not such an aggregate, or the stored rows
//! cannot compute `k` or `f`.
unique_ptr<ParsedExpression> DerivedDistinctCount(const SemanticAtom &atom, StoredBlockScope &scope) {
	if (!atom.row_filters.empty() || atom.aggregate->GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	auto &function = atom.aggregate->Cast<FunctionExpression>();
	if (!function.Distinct() || function.ExportState() || HasOrderBy(function) || ArgumentCount(function) != 1 ||
	    !StringUtil::CIEquals(function.FunctionName().GetIdentifierName(), "count")) {
		return nullptr;
	}
	auto key = scope.Rewrite(Argument(function, 0));
	if (!key) {
		return nullptr;
	}
	unique_ptr<ParsedExpression> filter;
	if (function.Filter()) {
		filter = scope.Rewrite(*function.Filter());
		if (!filter) {
			return nullptr;
		}
	}
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(std::move(key));
	return make_uniq<FunctionExpression>(function.FunctionName(), std::move(children), std::move(filter), nullptr,
	                                     true);
}

} // namespace

vector<SemanticTimeBucket> SemanticStoredTimeBuckets(const SemanticModel &model,
                                                     const SemanticMaterialization &materialization, idx_t b) {
	// the query blocks reading the block's rows have its home table and relationships (FirstRead): its stored
	// dimensions expand the same way for all of them
	auto &block = materialization.blocks[b];
	SemanticBlockKey key;
	key.home = block.home;
	key.using_relationships = block.using_relationships;
	key.non_additive_member = DConstants::INVALID_INDEX;
	key.cumulative = DConstants::INVALID_INDEX;
	auto stored = StoredDimensions(model, materialization, key);
	vector<SemanticTimeBucket> result;
	for (idx_t d = 0; d < stored->size(); d++) {
		auto bucket = RecognizeTimeBucket(model, *(*stored)[d], d);
		if (bucket) {
			result.push_back(std::move(*bucket));
		}
	}
	return result;
}

SemanticMaterializationMatcher::SemanticMaterializationMatcher(ClientContext &context, const SemanticModel &model)
    : context(context), model(model), enabled(true),
      candidates(model.materializations.begin(), model.materializations.end()) {
	Value setting;
	if (context.TryGetCurrentSetting(SEMANTIC_VIEW_MATERIALIZATIONS_SETTING, setting) && !setting.IsNull()) {
		enabled = BooleanValue::Get(setting);
	}
	// the coarsest first: they have the fewest groups to aggregate
	std::stable_sort(candidates.begin(), candidates.end(),
	                 [](const shared_ptr<SemanticMaterialization> &a, const shared_ptr<SemanticMaterialization> &b) {
		                 return a->dimension_count < b->dimension_count;
	                 });
}

const SemanticMaterializationStatus &
SemanticMaterializationMatcher::Status(const SemanticMaterialization &materialization) {
	auto entry = status_cache.find(&materialization);
	if (entry == status_cache.end()) {
		entry = status_cache.emplace(&materialization, GetMaterializationStatus(context, model, materialization)).first;
	}
	return entry->second;
}

unique_ptr<TableRef> SemanticMaterializationMatcher::StoredRows(const SemanticMaterialization &materialization,
                                                                idx_t block, const string &alias,
                                                                optional_ptr<const SemanticTimeRange> range) {
	auto table = make_uniq<BaseTableRef>();
	{
		lock_guard<mutex> guard(materialization.state->lock);
		auto &state = *materialization.state;
		table->SetQualifiedName(MakeQualifiedName(state.catalog, state.schema, state.tables[block]));
	}
	auto &status = Status(materialization);
	auto tail = status.tails.find(block);
	if (tail == status.tails.end() && !range) {
		return std::move(table);
	}
	auto &stored_block = materialization.blocks[block];
	auto states = [&](idx_t atom, const FunctionExpression &compiled) {
		return SemanticStateExpressions(stored_block.atoms[atom], compiled);
	};
	SemanticQueryCompiler compiler(model, context);
	auto stored = make_uniq<SelectNode>();
	stored->select_list.push_back(make_uniq<StarExpression>());
	stored->from_table = std::move(table);
	unique_ptr<QueryNode> rows = std::move(stored);
	if (tail != status.tails.end()) {
		// the stored states, and those of the rows inserted since: their aggregates merge them
		InsertedRowSources sources(model, stored_block.home, tail->second);
		SemanticCompileOptions options;
		options.sources = &sources;
		vector<unique_ptr<QueryNode>> children;
		children.push_back(std::move(rows));
		children.push_back(std::move(compiler.CompileStates(materialization.spec, block, states, options)->node));
		rows = UnionAllByName(std::move(children));
	}
	if (range) {
		// the whole buckets of the range, and the rows of its partial buckets at the edges, as states from the sources
		auto whole = make_uniq<SelectNode>();
		whole->select_list.push_back(make_uniq<StarExpression>());
		whole->from_table = MakeSubqueryRef(std::move(rows), alias);
		whole->where_clause =
		    WholeBucketFilter(*range, ColumnRef(SemanticDimensionColumn(range->bucket->dimension), alias));
		vector<unique_ptr<QueryNode>> children;
		children.push_back(std::move(whole));
		auto ts = SemanticMarkers::Classify(*range->bucket->ts);
		for (bool start_edge : {true, false}) {
			// without a lower (upper) bound, the edge at the start (end) has no rows
			if (!(start_edge ? range->lower : range->upper)) {
				continue;
			}
			SemanticCompileOptions options;
			options.row_filter = [&](SemanticJoinScope &scope, const vector<unique_ptr<ParsedExpression>> &) {
				return EdgeFilter(*range, scope.ColumnReference(ts.index, ts.column), start_edge);
			};
			children.push_back(std::move(compiler.CompileStates(materialization.spec, block, states, options)->node));
		}
		rows = UnionAllByName(std::move(children));
	}
	return MakeSubqueryRef(std::move(rows), alias);
}

SemanticInstantRange SemanticMaterializationMatcher::StoredInstants(const SemanticMaterialization &materialization,
                                                                    idx_t block, const SemanticTimeBucket &bucket) {
	auto &status = Status(materialization);
	if (!status.usable) {
		// its rows are not read
		return SemanticInstantRange();
	}
	string catalog, schema, table;
	{
		lock_guard<mutex> guard(materialization.state->lock);
		catalog = materialization.state->catalog;
		schema = materialization.state->schema;
		table = materialization.state->tables[block];
	}
	// the stored rows: from the start of their first bucket to the end of their last one
	auto result = ColumnInstants(context, catalog, schema, table, SemanticDimensionColumn(bucket.dimension));
	if (!Value::IsFinite(result.to)) {
		return SemanticInstantRange();
	}
	result.to.value += bucket.UnitSeconds() * Interval::MICROS_PER_SEC;
	auto tail = status.tails.find(block);
	if (tail == status.tails.end()) {
		return result;
	}
	// and the rows inserted since: those of the column's table
	auto ts = SemanticMarkers::Classify(*bucket.ts);
	auto &source = model.tables[ts.index];
	if (!source.IsBaseTable()) {
		return SemanticInstantRange();
	}
	auto inserted = ColumnInstants(context, source.catalog_name, source.schema_name, source.table_name, ts.column);
	result.from = MinValue(result.from, inserted.from);
	result.to = MaxValue(result.to, inserted.to);
	return result;
}

unique_ptr<SemanticStoredTimes>
SemanticMaterializationMatcher::StoredTimes(const SemanticMaterialization &materialization, idx_t block,
                                            const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts) {
	auto &stored = materialization.blocks[block];
	return make_uniq<SemanticStoredTimes>(context, stored.time_buckets, stored.home, expanded_conjuncts,
	                                      [&materialization, block, this](const SemanticTimeBucket &bucket) {
		                                      return StoredInstants(materialization, block, bucket);
	                                      });
}

template <class FUNC>
unique_ptr<SemanticMaterializedRead>
SemanticMaterializationMatcher::FirstRead(idx_t home, const vector<idx_t> &using_relationships,
                                          const SemanticBlockKey &block, FUNC match) {
	if (!enabled) {
		return nullptr;
	}
	auto build = [&](const SemanticMaterialization &materialization, idx_t b, StoredRead &found) {
		found.read->table = found.scope->BuildFrom(StoredRows(materialization, b, found.scope->Alias(), found.range));
		used = true;
		return std::move(found.read);
	};
	// a read of stored aggregates is preferred to the first one deriving some
	StoredRead fallback;
	optional_ptr<const SemanticMaterialization> fallback_materialization;
	idx_t fallback_block = 0;
	for (auto &materialization : candidates) {
		for (idx_t b = 0; b < materialization->blocks.size(); b++) {
			auto &stored = materialization->blocks[b];
			if (stored.home != home || stored.using_relationships != using_relationships) {
				continue;
			}
			StoredRead found = match(*materialization, b, StoredDimensions(model, *materialization, block));
			if (!found.read || !Status(*materialization).usable) {
				continue;
			}
			if (!found.derives) {
				return build(*materialization, b, found);
			}
			if (!fallback.read) {
				fallback = std::move(found);
				fallback_materialization = materialization.get();
				fallback_block = b;
			}
		}
	}
	return fallback.read ? build(*fallback_materialization, fallback_block, fallback) : nullptr;
}

unique_ptr<SemanticMaterializedRead> SemanticMaterializationMatcher::Find(const SemanticBlockRequest &request,
                                                                          SemanticExpressionCompiler &compiler,
                                                                          SemanticAliasGenerator &aliases) {
	auto &block = request.block;
	if (block.non_additive_member != DConstants::INVALID_INDEX || block.cumulative != DConstants::INVALID_INDEX) {
		return nullptr;
	}
	QueryConjuncts where(model, request.where, block);
	// every aggregate of the block (stored, or deriving: a distinct count of stored dimensions), and the query's
	// dimensions and filter computed from the stored rows
	auto match = [&](const SemanticMaterialization &materialization, idx_t b,
	                 SemanticStoredDimensions stored) -> StoredRead {
		auto &stored_block = materialization.blocks[b];
		vector<const SemanticMaterializedAtom *> found;
		for (auto *atom : request.atoms) {
			found.push_back(
			    StoredAtom(stored_block, *atom, [](const SemanticAtom &stored_atom, const SemanticAtom &other) {
				    return stored_atom.Equals(other);
			    }));
		}
		StoredRead result;
		result.derives = std::find(found.begin(), found.end(), nullptr) != found.end();
		result.times = StoredTimes(materialization, b, where.expanded);
		result.scope =
		    make_uniq<StoredBlockScope>(model, stored, *result.times, block, MATERIALIZATION_ALIAS, compiler, aliases);
		result.read = make_uniq<SemanticMaterializedRead>();
		auto &scope = *result.scope;
		auto &read = *result.read;
		vector<const SemanticMaterializedAtom *> stored_atoms;
		for (idx_t a = 0; a < found.size(); a++) {
			if (found[a]) {
				stored_atoms.push_back(found[a]);
				read.aggregates.push_back(SemanticRollupExpression(*found[a], scope.Alias()));
				continue;
			}
			auto derived = DerivedDistinctCount(*request.atoms[a], scope);
			if (!derived) {
				return {};
			}
			read.aggregates.push_back(std::move(derived));
		}
		if (!scope.RewriteGrouping(request.dimensions, read.dimensions) || !scope.Aggregates(stored_atoms)) {
			return {};
		}
		if (request.where) {
			read.where = scope.Rewrite(*request.where);
			// else a range filter at a stored time bucket
			if (!read.where && !ReadRange(where, stored_atoms, result)) {
				return {};
			}
		}
		return result;
	};
	return FirstRead(block.home, block.using_relationships, block, match);
}

unique_ptr<SemanticMaterializedRead>
SemanticMaterializationMatcher::FindChild(const SemanticAtom &atom,
                                          const vector<vector<unique_ptr<ParsedExpression>>> &keys,
                                          SemanticExpressionCompiler &compiler, SemanticAliasGenerator &aliases) {
	auto block = atom.BlockKey();
	// nested in the query (correlated with its rows)
	auto alias = aliases.NestedPrefix() + "mat";
	// correlated with the query's rows: its WHERE bounds none of the instants read
	const vector<unique_ptr<ParsedExpression>> no_conjuncts;
	// the aggregate stored, or deriving: a distinct count of stored dimensions
	auto match = [&](const SemanticMaterialization &materialization, idx_t b,
	                 SemanticStoredDimensions stored) -> StoredRead {
		auto &stored_block = materialization.blocks[b];
		auto stored_atom = StoredAtom(stored_block, atom, StoresChildAggregate);
		vector<const SemanticMaterializedAtom *> stored_atoms;
		if (stored_atom) {
			stored_atoms.push_back(stored_atom);
		}
		auto times = StoredTimes(materialization, b, no_conjuncts);
		for (auto &alternative : keys) {
			StoredRead result;
			result.scope = make_uniq<StoredBlockScope>(model, stored, *times, block, alias, compiler, aliases);
			result.read = make_uniq<SemanticMaterializedRead>();
			auto value = stored_atom ? SemanticGroupValueExpression(*stored_atom, alias)
			                         : DerivedDistinctCount(atom, *result.scope);
			if (!value) {
				return {};
			}
			vector<const ParsedExpression *> exprs;
			for (auto &key : alternative) {
				exprs.push_back(key.get());
			}
			// the rows of one key are one stored group, or are rolled up
			if (result.scope->RewriteGrouping(exprs, result.read->dimensions) &&
			    result.scope->Aggregates(stored_atoms)) {
				result.read->aggregates.push_back(std::move(value));
				result.times = std::move(times);
				result.derives = !stored_atom;
				return result;
			}
		}
		return {};
	};
	return FirstRead(atom.home, atom.context.using_relationships, block, match);
}

} // namespace duckdb
