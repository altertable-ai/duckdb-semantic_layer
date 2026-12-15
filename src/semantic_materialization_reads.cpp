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
//! whose referencing key the stored rows can compute: the expressions reading it are compiled in a join scope rooted
//! at the referenced table, LEFT JOINed (many-to-one, so no stored row is repeated) on that key.
class StoredBlockScope {
public:
	StoredBlockScope(const SemanticModel &model, const SemanticMaterialization &materialization,
	                 const SemanticBlockKey &block, string alias, SemanticExpressionCompiler &compiler,
	                 SemanticAliasGenerator &aliases)
	    : model(model), block(block), alias(std::move(alias)), compiler(compiler), aliases(aliases) {
		for (idx_t d = 0; d < materialization.dimension_count; d++) {
			stored.push_back(ExpandMembers(model, *materialization.spec.items[d].resolved, block));
		}
	}

	//! Row-level `expr` (resolved) over the stored rows, or null when they cannot compute it
	unique_ptr<ParsedExpression> Rewrite(const ParsedExpression &expr) {
		auto direct = RewriteOverDimensions(*ExpandMembers(model, expr, block));
		return direct ? std::move(direct) : RewriteJoined(expr);
	}

	//! The stored dimension a rewritten expression is, or invalid
	optional_idx StoredDimension(const ParsedExpression &rewritten) const {
		for (idx_t d = 0; d < stored.size(); d++) {
			if (rewritten.Equals(*Dimension(d))) {
				return d;
			}
		}
		return optional_idx();
	}

	idx_t DimensionCount() const {
		return stored.size();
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
		//! The referencing key over the stored rows (and earlier join-backs)
		vector<unique_ptr<ParsedExpression>> keys;
		unique_ptr<SemanticJoinScope> scope;
	};

	unique_ptr<ParsedExpression> Dimension(idx_t d) const {
		return ColumnRef(SemanticDimensionColumn(d), alias);
	}

	//! `expr` (with expanded members) over the stored dimensions only, or null when it reads anything else
	unique_ptr<ParsedExpression> RewriteOverDimensions(const ParsedExpression &expr) const {
		for (idx_t d = 0; d < stored.size(); d++) {
			if (expr.Equals(*stored[d])) {
				return Dimension(d);
			}
		}
		if (!SemanticMarkers::Classify(expr).Is(SemanticRefKind::NONE) ||
		    expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			return nullptr;
		}
		return RewriteChildren(expr, [&](const ParsedExpression &child) { return RewriteOverDimensions(child); });
	}

	//! `expr` over the stored dimensions and the tables joined back, or null
	unique_ptr<ParsedExpression> RewriteJoined(const ParsedExpression &expr) {
		auto expanded = ExpandMembers(model, expr, block);
		for (idx_t d = 0; d < stored.size(); d++) {
			if (expanded->Equals(*stored[d])) {
				return Dimension(d);
			}
		}
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			return nullptr;
		}
		auto ref = SemanticMarkers::Classify(expr);
		bool row_member = ref.Is(SemanticRefKind::MEMBER) && model.members[ref.index].IsRowLevel();
		if (ref.Is(SemanticRefKind::COLUMN) || row_member) {
			auto table = row_member ? model.members[ref.index].table : ref.index;
			if (model.IsTimeSpine(table)) {
				return nullptr;
			}
			if (table != block.home && model.Reaches(block.home, table)) {
				auto join = JoinBackTo(table);
				if (join) {
					try {
						auto result = compiler.Row(expr, *join->scope, DConstants::INVALID_INDEX, "Invalid dimension");
						result->SetAlias(expr.GetAlias());
						return result;
					} catch (std::exception &) {
						// compiled from the sources instead, which reports the error
						return nullptr;
					}
				}
			}
			if (!row_member) {
				return nullptr;
			}
			auto result = RewriteJoined(*model.members[ref.index].resolved);
			if (result) {
				result->SetAlias(expr.GetAlias());
			}
			return result;
		}
		if (!ref.Is(SemanticRefKind::NONE)) {
			return nullptr;
		}
		return RewriteChildren(expr, [&](const ParsedExpression &child) { return RewriteJoined(child); });
	}

	//! The join-back reading `table`: through the first joinable relationship of its path, or null
	optional_ptr<JoinBack> JoinBackTo(idx_t table) {
		vector<SemanticEdge> path;
		if (model.TryPath(block.home, table, block.using_relationships, path) != SemanticPathResult::FOUND) {
			return nullptr;
		}
		for (auto &edge : path) {
			auto &rel = model.relationships[edge.relationship];
			if (rel.asof_index != DConstants::INVALID_INDEX || rel.is_range || model.IsTimeSpine(edge.target)) {
				return nullptr;
			}
			if (edge.reversed) {
				continue;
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
		auto join = make_uniq<JoinBack>();
		join->relationship = relationship;
		// the referencing key, else the referenced one when it is stored (NULL for rows without a referenced row, which
		// the join leaves NULL too)
		for (auto referenced : {false, true}) {
			join->keys.clear();
			for (idx_t c = 0; c < rel.from_columns.size(); c++) {
				auto member = rel.from_members.empty() ? DConstants::INVALID_INDEX : rel.from_members[c];
				auto key = referenced ? SemanticMarkers::Column(rel.to_table, rel.to_columns[c])
				           : member == DConstants::INVALID_INDEX
				               ? SemanticMarkers::Column(rel.from_table, rel.from_columns[c])
				               : SemanticMarkers::Member(member);
				auto rewritten = Rewrite(*key);
				if (!rewritten) {
					break;
				}
				join->keys.push_back(std::move(rewritten));
			}
			if (join->keys.size() == rel.from_columns.size()) {
				break;
			}
		}
		if (join->keys.size() != rel.from_columns.size()) {
			return nullptr;
		}
		join->scope = make_uniq<SemanticJoinScope>(model, aliases, rel.to_table, block.using_relationships,
		                                           aliases.NestedPrefix());
		joins.push_back(std::move(join));
		attempted[relationship] = joins.back().get();
		return joins.back().get();
	}

	const SemanticModel &model;
	SemanticBlockKey block;
	string alias;
	SemanticExpressionCompiler &compiler;
	SemanticAliasGenerator &aliases;
	//! The stored dimensions, with expanded members
	vector<unique_ptr<ParsedExpression>> stored;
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
		children.push_back(ConstantExpression::FromValue(Value(tail.catalog)));
		children.push_back(ConstantExpression::FromValue(Value(tail.schema)));
		children.push_back(ConstantExpression::FromValue(Value(tail.table)));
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

//! The value of a child aggregation read at the stored grain (each key one stored group, or none: a row without child
//! rows). A count over no rows is 0, which the missing group must give too; other aggregates stored as they are
//! answer only when they are known to be NULL over no rows. Null when the aggregate cannot be read this way.
unique_ptr<ParsedExpression> StoredGroupValue(const SemanticMaterializedAtom &atom, const string &alias) {
	auto value = SemanticRollupExpression(atom, alias);
	if (SemanticAggregateKindMerges(atom.kind)) {
		return value;
	}
	auto name = StringUtil::Lower(atom.atom.aggregate->Cast<FunctionExpression>().FunctionName().GetIdentifierName());
	static const case_insensitive_set_t COUNTS {"count", "count_star", "count_if", "countif", "approx_count_distinct"};
	static const case_insensitive_set_t NULL_WHEN_EMPTY {"sum",
	                                                     "avg",
	                                                     "mean",
	                                                     "min",
	                                                     "max",
	                                                     "median",
	                                                     "mode",
	                                                     "quantile",
	                                                     "quantile_cont",
	                                                     "quantile_disc",
	                                                     "approx_quantile",
	                                                     "list",
	                                                     "array_agg",
	                                                     "string_agg",
	                                                     "group_concat",
	                                                     "listagg",
	                                                     "first",
	                                                     "last",
	                                                     "any_value",
	                                                     "arbitrary",
	                                                     "arg_min",
	                                                     "arg_max",
	                                                     "argmin",
	                                                     "argmax",
	                                                     "min_by",
	                                                     "max_by",
	                                                     "bool_and",
	                                                     "bool_or",
	                                                     "stddev",
	                                                     "stddev_samp",
	                                                     "stddev_pop",
	                                                     "variance",
	                                                     "var_samp",
	                                                     "var_pop",
	                                                     "product"};
	if (COUNTS.count(name)) {
		auto coalesce = make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE);
		coalesce->GetChildrenMutable().push_back(std::move(value));
		coalesce->GetChildrenMutable().push_back(
		    make_uniq<CastExpression>(atom.type, ConstantExpression::FromValue(Value::BIGINT(0))));
		return std::move(coalesce);
	}
	return NULL_WHEN_EMPTY.count(name) ? std::move(value) : nullptr;
}

} // namespace

SemanticMaterializationMatcher::SemanticMaterializationMatcher(ClientContext &context, const SemanticModel &model)
    : context(context), model(model), enabled(true) {
	Value setting;
	if (context.TryGetCurrentSetting(SEMANTIC_VIEW_MATERIALIZATIONS_SETTING, setting) && !setting.IsNull()) {
		enabled = BooleanValue::Get(setting);
	}
}

const SemanticMaterializationStatus &
SemanticMaterializationMatcher::Status(const SemanticMaterialization &materialization) {
	auto entry = status_cache.find(&materialization);
	if (entry == status_cache.end()) {
		entry = status_cache.emplace(&materialization, GetMaterializationStatus(context, model, materialization)).first;
	}
	return entry->second;
}

vector<shared_ptr<SemanticMaterialization>> SemanticMaterializationMatcher::Candidates() const {
	vector<shared_ptr<SemanticMaterialization>> candidates(model.materializations.begin(),
	                                                       model.materializations.end());
	std::stable_sort(candidates.begin(), candidates.end(),
	                 [](const shared_ptr<SemanticMaterialization> &a, const shared_ptr<SemanticMaterialization> &b) {
		                 return a->dimension_count < b->dimension_count;
	                 });
	return candidates;
}

unique_ptr<TableRef> SemanticMaterializationMatcher::StoredRows(const SemanticMaterialization &materialization,
                                                                idx_t block, const string &alias) {
	auto table = make_uniq<BaseTableRef>();
	{
		lock_guard<mutex> guard(materialization.state->lock);
		auto &state = *materialization.state;
		table->SetQualifiedName(MakeQualifiedName(state.catalog, state.schema, state.tables[block]));
	}
	auto &status = Status(materialization);
	auto tail = status.tails.find(block);
	if (tail == status.tails.end()) {
		return std::move(table);
	}
	// the stored states, and those of the rows inserted since: their aggregates merge them
	auto &stored_block = materialization.blocks[block];
	InsertedRowSources sources(model, stored_block.home, tail->second);
	SemanticCompileOptions options;
	options.sources = &sources;
	SemanticQueryCompiler compiler(model, context);
	auto inserted = compiler.CompileStates(
	    materialization.spec, block,
	    [&](idx_t atom, const FunctionExpression &compiled) {
		    return SemanticStateExpressions(stored_block.atoms[atom], compiled);
	    },
	    options);
	auto stored = make_uniq<SelectNode>();
	stored->select_list.push_back(make_uniq<StarExpression>());
	stored->from_table = std::move(table);
	auto rows = make_uniq<SetOperationNode>();
	rows->setop_type = SetOperationType::UNION_BY_NAME;
	rows->setop_all = true;
	rows->children.push_back(std::move(stored));
	rows->children.push_back(std::move(inserted->node));
	return MakeSubqueryRef(std::move(rows), alias);
}

unique_ptr<SemanticMaterializedRead> SemanticMaterializationMatcher::Find(
    const SemanticBlockKey &block, const vector<idx_t> &atoms, const vector<SemanticAtom> &all_atoms,
    const vector<const ParsedExpression *> &dimensions, optional_ptr<const ParsedExpression> where,
    SemanticExpressionCompiler &compiler, SemanticAliasGenerator &aliases) {
	if (!enabled || block.non_additive_member != DConstants::INVALID_INDEX ||
	    block.cumulative != DConstants::INVALID_INDEX) {
		return nullptr;
	}
	for (auto &materialization : Candidates()) {
		for (idx_t b = 0; b < materialization->blocks.size(); b++) {
			auto &stored = materialization->blocks[b];
			if (stored.home != block.home || stored.using_relationships != block.using_relationships) {
				continue;
			}
			// every aggregate of the query block must be stored
			vector<const SemanticMaterializedAtom *> mapped;
			for (auto a : atoms) {
				auto &atom = all_atoms[a];
				optional_ptr<const SemanticMaterializedAtom> found;
				for (auto &candidate : stored.atoms) {
					if (candidate.atom.Equals(atom)) {
						found = &candidate;
						break;
					}
				}
				if (!found) {
					break;
				}
				mapped.push_back(found.get());
			}
			if (mapped.size() != atoms.size()) {
				continue;
			}
			// the query's dimensions and filter must be computable from the stored rows
			StoredBlockScope scope(model, *materialization, block, MATERIALIZATION_ALIAS, compiler, aliases);
			auto read = make_uniq<SemanticMaterializedRead>();
			set<idx_t> grouped;
			bool computable = true;
			for (auto *dimension : dimensions) {
				auto rewritten = scope.Rewrite(*dimension);
				if (!rewritten) {
					computable = false;
					break;
				}
				auto stored_dimension = scope.StoredDimension(*rewritten);
				if (stored_dimension.IsValid()) {
					grouped.insert(stored_dimension.GetIndex());
				}
				read->dimensions.push_back(std::move(rewritten));
			}
			if (computable && where) {
				read->where = scope.Rewrite(*where);
				computable = read->where != nullptr;
			}
			if (!computable) {
				continue;
			}
			// grouping by fewer dimensions than stored rolls the stored groups up
			bool rollup = grouped.size() != materialization->dimension_count;
			bool rollup_possible = true;
			for (auto *atom : mapped) {
				rollup_possible = rollup_possible && SemanticAggregateKindMerges(atom->kind);
			}
			if ((rollup && !rollup_possible) || !Status(*materialization).usable) {
				continue;
			}
			read->table = scope.BuildFrom(StoredRows(*materialization, b, MATERIALIZATION_ALIAS));
			for (auto *atom : mapped) {
				read->aggregates.push_back(SemanticRollupExpression(*atom, MATERIALIZATION_ALIAS));
			}
			used = true;
			return read;
		}
	}
	return nullptr;
}

unique_ptr<SemanticMaterializedRead>
SemanticMaterializationMatcher::FindChild(const SemanticAtom &atom,
                                          const vector<vector<unique_ptr<ParsedExpression>>> &keys,
                                          SemanticExpressionCompiler &compiler, SemanticAliasGenerator &aliases) {
	if (!enabled) {
		return nullptr;
	}
	auto block = atom.BlockKey();
	for (auto &materialization : Candidates()) {
		for (idx_t b = 0; b < materialization->blocks.size(); b++) {
			auto &stored = materialization->blocks[b];
			if (stored.home != atom.home || stored.using_relationships != atom.context.using_relationships) {
				continue;
			}
			optional_ptr<const SemanticMaterializedAtom> found;
			for (auto &candidate : stored.atoms) {
				if (StoresChildAggregate(candidate.atom, atom)) {
					found = &candidate;
					break;
				}
			}
			if (!found) {
				continue;
			}
			for (auto &alternative : keys) {
				StoredBlockScope scope(model, *materialization, block, aliases.NestedPrefix() + "mat", compiler,
				                       aliases);
				vector<unique_ptr<ParsedExpression>> rewritten;
				set<idx_t> grouped;
				for (auto &key : alternative) {
					auto expr = scope.Rewrite(*key);
					if (!expr) {
						break;
					}
					auto stored_dimension = scope.StoredDimension(*expr);
					if (stored_dimension.IsValid()) {
						grouped.insert(stored_dimension.GetIndex());
					}
					rewritten.push_back(std::move(expr));
				}
				if (rewritten.size() != alternative.size()) {
					continue;
				}
				// the rows of one key are one stored group, or are rolled up
				if (grouped.size() != scope.DimensionCount() && !SemanticAggregateKindMerges(found->kind)) {
					continue;
				}
				auto value = StoredGroupValue(*found, scope.Alias());
				if (!value) {
					break;
				}
				if (!Status(*materialization).usable) {
					break;
				}
				auto read = make_uniq<SemanticMaterializedRead>();
				read->table = scope.BuildFrom(StoredRows(*materialization, b, scope.Alias()));
				read->dimensions = std::move(rewritten);
				read->aggregates.push_back(std::move(value));
				used = true;
				return read;
			}
		}
	}
	return nullptr;
}

} // namespace duckdb
