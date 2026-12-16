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

//! A stored time bucket of a block's rows, with the instants the query reads of its column (CoarsenBucket)
struct StoredTimeBucket {
	unique_ptr<SemanticTimeBucket> bucket;
	timestamp_t from;
	timestamp_t to;
};

//! The stored time buckets of the block's rows `accept` takes, and the range filter the conjuncts of `where` put on the
//! column of one of them (null without one, or when a bound calls a volatile function: evaluated more than once, its
//! values would differ)
struct StoredBucketRange {
	vector<unique_ptr<SemanticTimeBucket>> buckets;
	vector<const ParsedExpression *> conjuncts;
	unique_ptr<SemanticTimeRange> range;
};

template <class FUNC>
StoredBucketRange FindStoredBucketRange(ClientContext &context, const SemanticModel &model,
                                        const vector<unique_ptr<ParsedExpression>> &stored,
                                        optional_ptr<const ParsedExpression> where, const SemanticBlockKey &block,
                                        FUNC accept) {
	StoredBucketRange result;
	for (idx_t d = 0; d < stored.size(); d++) {
		auto bucket = RecognizeTimeBucket(model, *stored[d], d);
		if (bucket && accept(*bucket)) {
			result.buckets.push_back(std::move(bucket));
		}
	}
	if (!where || result.buckets.empty()) {
		return result;
	}
	SplitConjuncts(*where, result.conjuncts);
	vector<unique_ptr<ParsedExpression>> expanded;
	for (auto *conjunct : result.conjuncts) {
		expanded.push_back(ExpandMembers(model, *conjunct, block));
	}
	result.range = FindTimeRange(model, expanded, result.buckets);
	if (result.range && HasVolatileBound(context, *result.range)) {
		result.range.reset();
	}
	return result;
}

//! The stored UTC buckets of a minute or an hour, from which coarser buckets of other zones are computed, with the
//! range `where` puts on their column (the defaults of EvaluateTimeRange without one)
vector<StoredTimeBucket> StoredTimeBuckets(ClientContext &context, const SemanticModel &model,
                                           const vector<unique_ptr<ParsedExpression>> &stored,
                                           optional_ptr<const ParsedExpression> where, const SemanticBlockKey &block) {
	auto found = FindStoredBucketRange(context, model, stored, where, block, [](const SemanticTimeBucket &bucket) {
		return StringUtil::CIEquals(bucket.zone, "UTC") && bucket.unit != "day";
	});
	timestamp_t from, to, default_from, default_to;
	EvaluateTimeRange(context, found.range.get(), from, to);
	EvaluateTimeRange(context, nullptr, default_from, default_to);
	vector<StoredTimeBucket> result;
	for (auto &bucket : found.buckets) {
		bool ranged = found.range && bucket->ts->Equals(*found.range->bucket->ts);
		result.push_back({std::move(bucket), ranged ? from : default_from, ranged ? to : default_to});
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
//! coarser than a stored time bucket are computed from it (CoarsenBucket).
class StoredBlockScope {
public:
	StoredBlockScope(ClientContext &context, const SemanticModel &model, SemanticStoredDimensions stored,
	                 vector<StoredTimeBucket> buckets, const SemanticBlockKey &block, string alias,
	                 SemanticExpressionCompiler &compiler, SemanticAliasGenerator &aliases)
	    : context(context), model(model), stored(std::move(stored)), buckets(std::move(buckets)), block(block),
	      alias(std::move(alias)), compiler(compiler), aliases(aliases) {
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
		if (buckets.empty()) {
			return nullptr;
		}
		auto ref = SemanticMarkers::Classify(expanded);
		unique_ptr<ParsedExpression> spine_day;
		if (ref.Is(SemanticRefKind::COLUMN) && model.IsTimeSpine(ref.index)) {
			spine_day = TimeSpineDay();
			if (!spine_day) {
				return nullptr;
			}
		}
		for (auto &stored_bucket : buckets) {
			auto result =
			    CoarsenBucket(context, model, spine_day ? *spine_day : expanded, *stored_bucket.bucket,
			                  Dimension(stored_bucket.bucket->dimension), stored_bucket.from, stored_bucket.to);
			if (result) {
				return result;
			}
		}
		return nullptr;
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

	ClientContext &context;
	const SemanticModel &model;
	SemanticStoredDimensions stored;
	vector<StoredTimeBucket> buckets;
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
	unique_ptr<StoredBlockScope> scope;
	unique_ptr<SemanticMaterializedRead> read;
	//! The stored time buckets of the block's rows, and the range filter of the query read at one of them (the whole
	//! buckets from the stored rows, the partial ones from the sources), or null
	vector<unique_ptr<SemanticTimeBucket>> buckets;
	unique_ptr<SemanticTimeRange> range;
};

//! Reads `where` as a range filter on a column of the block's home table at a stored UTC bucket of it, the other
//! conjuncts rewritten over the stored rows into result.read->where; false (leaving `result` unchanged) when it is
//! not one. The stored rows and the edges are rolled up together, so every stored atom must merge. Buckets of other
//! zones are not read: their hours are not always contiguous instants (when clocks go back, the repeated hour starts
//! before timezone(zone, h)).
bool ReadRange(ClientContext &context, const SemanticModel &model, const ParsedExpression &where,
               const SemanticBlockKey &block, const vector<unique_ptr<ParsedExpression>> &stored,
               const vector<const SemanticMaterializedAtom *> &stored_atoms, StoredRead &result) {
	if (!std::all_of(stored_atoms.begin(), stored_atoms.end(),
	                 [](const SemanticMaterializedAtom *atom) { return SemanticAggregateKindMerges(atom->kind); })) {
		return false;
	}
	auto found = FindStoredBucketRange(context, model, stored, &where, block, [&](const SemanticTimeBucket &bucket) {
		return SemanticMarkers::Classify(*bucket.ts).index == block.home && StringUtil::CIEquals(bucket.zone, "UTC");
	});
	if (!found.range) {
		return false;
	}
	auto &conjuncts = found.conjuncts;
	auto &range = found.range;
	vector<unique_ptr<ParsedExpression>> rest;
	for (idx_t c = 0; c < conjuncts.size(); c++) {
		if (range->conjuncts.count(c)) {
			continue;
		}
		auto rewritten = result.scope->Rewrite(*conjuncts[c]);
		if (!rewritten) {
			return false;
		}
		rest.push_back(std::move(rewritten));
	}
	result.read->where = AndAll(std::move(rest));
	result.buckets = std::move(found.buckets);
	result.range = std::move(range);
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

//! Per atom, the stored atom of `block` computing it (`stores(stored, atom)`), or empty when one is not stored
template <class FUNC>
vector<const SemanticMaterializedAtom *> StoredAtoms(const SemanticMaterializedBlock &block,
                                                     const vector<const SemanticAtom *> &atoms, FUNC stores) {
	vector<const SemanticMaterializedAtom *> result;
	for (auto *atom : atoms) {
		auto found = StoredAtom(block, *atom, stores);
		if (!found) {
			return {};
		}
		result.push_back(found);
	}
	return result;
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
	auto ordered = function.OrderBy() && !function.OrderBy()->orders.empty();
	if (!function.Distinct() || function.ExportState() || ordered || ArgumentCount(function) != 1 ||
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

optional_idx SemanticSortDimension(const SemanticModel &model, const SemanticMaterialization &materialization,
                                   idx_t b) {
	auto &block = materialization.blocks[b];
	if (block.atoms.empty()) {
		return optional_idx();
	}
	auto stored = StoredDimensions(model, materialization, block.atoms[0].atom.BlockKey());
	optional_idx result;
	for (idx_t d = 0; d < stored->size(); d++) {
		auto bucket = RecognizeTimeBucket(model, *(*stored)[d], d);
		if (!bucket) {
			continue;
		}
		if (StringUtil::CIEquals(bucket->zone, "UTC")) {
			return d;
		}
		if (!result.IsValid()) {
			result = d;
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
	auto union_all = [](vector<unique_ptr<QueryNode>> children) -> unique_ptr<QueryNode> {
		if (children.size() == 1) {
			return std::move(children[0]);
		}
		auto result = make_uniq<SetOperationNode>();
		result->setop_type = SetOperationType::UNION_BY_NAME;
		result->setop_all = true;
		result->children = std::move(children);
		return std::move(result);
	};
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
		rows = union_all(std::move(children));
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
		rows = union_all(std::move(children));
	}
	return MakeSubqueryRef(std::move(rows), alias);
}

template <class FUNC>
unique_ptr<SemanticMaterializedRead>
SemanticMaterializationMatcher::FirstRead(idx_t home, const vector<idx_t> &using_relationships,
                                          const SemanticBlockKey &block, FUNC match) {
	if (!enabled) {
		return nullptr;
	}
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
			found.read->table =
			    found.scope->BuildFrom(StoredRows(*materialization, b, found.scope->Alias(), found.range.get()));
			used = true;
			return std::move(found.read);
		}
	}
	return nullptr;
}

unique_ptr<SemanticMaterializedRead> SemanticMaterializationMatcher::Find(const SemanticBlockRequest &request,
                                                                          SemanticExpressionCompiler &compiler,
                                                                          SemanticAliasGenerator &aliases) {
	auto &block = request.block;
	if (block.non_additive_member != DConstants::INVALID_INDEX || block.cumulative != DConstants::INVALID_INDEX) {
		return nullptr;
	}
	// a materialization storing every aggregate is preferred to one deriving some of them
	auto match = [&](bool derive, const SemanticMaterialization &materialization, idx_t b,
	                 SemanticStoredDimensions stored) -> StoredRead {
		// every aggregate of the block (stored, or a distinct count of stored dimensions), and the query's dimensions
		// and filter computed from the stored rows
		// the range of the query bounds the offsets its coarser buckets are checked over
		auto buckets = StoredTimeBuckets(context, model, *stored, request.where, block);
		StoredRead result {make_uniq<StoredBlockScope>(context, model, stored, std::move(buckets), block,
		                                               MATERIALIZATION_ALIAS, compiler, aliases),
		                   make_uniq<SemanticMaterializedRead>()};
		auto &scope = *result.scope;
		auto &read = *result.read;
		vector<const SemanticMaterializedAtom *> stored_atoms;
		vector<unique_ptr<ParsedExpression>> derived;
		for (auto *atom : request.atoms) {
			auto found = StoredAtom(
			    materialization.blocks[b], *atom,
			    [](const SemanticAtom &stored_atom, const SemanticAtom &other) { return stored_atom.Equals(other); });
			if (found) {
				stored_atoms.push_back(found);
				derived.push_back(nullptr);
			} else {
				derived.push_back(derive ? DerivedDistinctCount(*atom, scope) : nullptr);
				if (!derived.back()) {
					return {};
				}
			}
		}
		if (!scope.RewriteGrouping(request.dimensions, read.dimensions) || !scope.Aggregates(stored_atoms)) {
			return {};
		}
		if (request.where) {
			read.where = scope.Rewrite(*request.where);
			// else a range filter at a stored time bucket
			if (!read.where && !ReadRange(context, model, *request.where, block, *stored, stored_atoms, result)) {
				return {};
			}
		}
		idx_t next_stored = 0;
		for (auto &aggregate : derived) {
			read.aggregates.push_back(aggregate
			                              ? std::move(aggregate)
			                              : SemanticRollupExpression(*stored_atoms[next_stored++], scope.Alias()));
		}
		return result;
	};
	auto stored_only = [&](const SemanticMaterialization &materialization, idx_t b, SemanticStoredDimensions stored) {
		return match(false, materialization, b, std::move(stored));
	};
	auto read = FirstRead(block.home, block.using_relationships, block, stored_only);
	if (read) {
		return read;
	}
	return FirstRead(block.home, block.using_relationships, block,
	                 [&](const SemanticMaterialization &materialization, idx_t b, SemanticStoredDimensions stored) {
		                 return match(true, materialization, b, std::move(stored));
	                 });
}

unique_ptr<SemanticMaterializedRead>
SemanticMaterializationMatcher::FindChild(const SemanticAtom &atom,
                                          const vector<vector<unique_ptr<ParsedExpression>>> &keys,
                                          SemanticExpressionCompiler &compiler, SemanticAliasGenerator &aliases) {
	auto block = atom.BlockKey();
	// nested in the query (correlated with its rows)
	auto alias = aliases.NestedPrefix() + "mat";
	// a materialization storing the aggregate is preferred to one deriving it (a distinct count of stored dimensions)
	auto match = [&](bool derive, const SemanticMaterialization &materialization, idx_t b,
	                 SemanticStoredDimensions stored) -> StoredRead {
		auto atoms = StoredAtoms(materialization.blocks[b], {&atom}, StoresChildAggregate);
		if (atoms.empty() && !derive) {
			return {};
		}
		for (auto &alternative : keys) {
			StoredRead result {make_uniq<StoredBlockScope>(context, model, stored,
			                                               StoredTimeBuckets(context, model, *stored, nullptr, block),
			                                               block, alias, compiler, aliases),
			                   make_uniq<SemanticMaterializedRead>()};
			auto value = atoms.empty() ? DerivedDistinctCount(atom, *result.scope)
			                           : SemanticGroupValueExpression(*atoms[0], alias);
			if (!value) {
				return {};
			}
			vector<const ParsedExpression *> exprs;
			for (auto &key : alternative) {
				exprs.push_back(key.get());
			}
			// the rows of one key are one stored group, or are rolled up
			if (result.scope->RewriteGrouping(exprs, result.read->dimensions) && result.scope->Aggregates(atoms)) {
				result.read->aggregates.push_back(std::move(value));
				return result;
			}
		}
		return {};
	};
	auto read =
	    FirstRead(atom.home, atom.context.using_relationships, block,
	              [&](const SemanticMaterialization &materialization, idx_t b, SemanticStoredDimensions stored) {
		              return match(false, materialization, b, std::move(stored));
	              });
	if (read) {
		return read;
	}
	return FirstRead(atom.home, atom.context.using_relationships, block,
	                 [&](const SemanticMaterialization &materialization, idx_t b, SemanticStoredDimensions stored) {
		                 return match(true, materialization, b, std::move(stored));
	                 });
}

} // namespace duckdb
