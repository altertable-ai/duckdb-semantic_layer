#include "semantic_join_scope.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "semantic_ast_helpers.hpp"
#include "semantic_markers.hpp"
#include "semantic_time_spine.hpp"

namespace duckdb {

SemanticJoinScope::SemanticJoinScope(const SemanticModel &model, SemanticAliasGenerator &aliases, idx_t base,
                                     vector<idx_t> using_relationships, string prefix,
                                     optional_ptr<const SemanticTableSources> sources,
                                     optional_ptr<SemanticBlockDependencies> dependencies)
    : model(model), aliases(aliases), base(base), using_relationships(std::move(using_relationships)),
      prefix(std::move(prefix)), sources(sources), dependencies(dependencies) {
	present.insert(base);
}

SemanticJoinScope SemanticJoinScope::Nested(idx_t nested_base, idx_t context) {
	SemanticJoinScope result(model, aliases, nested_base, using_relationships, aliases.NestedPrefix(), sources,
	                         dependencies);
	result.depth = depth + 1;
	result.outer = this;
	result.outer_context = context;
	return result;
}

unique_ptr<TableRef> SemanticJoinScope::Source(idx_t table) const {
	if (dependencies) {
		auto reads = dependencies;
		(depth == 0 ? reads->tables : reads->nested_tables).insert(table);
		reads->scans[table]++;
	}
	return sources ? sources->Source(table) : model.tables[table].source->Copy();
}

string SemanticJoinScope::AliasOf(idx_t table) const {
	return prefix + model.tables[table].name;
}

bool SemanticJoinScope::BelongsToOuter(idx_t table) const {
	return outer && model.Reaches(outer_context, table);
}

string SemanticJoinScope::Ensure(idx_t table) {
	if (BelongsToOuter(table)) {
		reads_outer = true;
		return outer->Ensure(table);
	}
	idx_t current = base;
	for (auto &edge : model.Path(base, table, using_relationships)) {
		auto &rel = model.relationships[edge.relationship];
		if (rel.is_range) {
			throw BinderException("Semantic view \"%s\": logical table \"%s\" is reached through the range "
			                      "relationship \"%s\" and cannot be used here",
			                      model.Name().name, model.tables[table].name, rel.name);
		}
		if (model.IsTimeSpine(edge.target)) {
			throw InternalException("semantic view time spine \"%s\" must not be joined", model.tables[table].name);
		}
		if (present.insert(edge.target).second) {
			Joined join {edge.target, edge, current, {}};
			if (!edge.reversed && rel.KeyedByMember()) {
				// the key's own joins come first
				for (idx_t c = 0; c < rel.from_columns.size(); c++) {
					join.member_keys.push_back(
					    rel.from_members[c] == DConstants::INVALID_INDEX ? nullptr : ReferencingKey(rel, c));
				}
			}
			joins.push_back(std::move(join));
		}
		current = edge.target;
	}
	return AliasOf(table);
}

unique_ptr<ParsedExpression> SemanticJoinScope::ColumnReference(idx_t table, const string &column, idx_t reader) {
	if (BelongsToOuter(table)) {
		reads_outer = true;
		return outer->ColumnReference(table, column, reader);
	}
	if (model.IsTimeSpine(table) && table != base) {
		return TimeColumn(table, reader);
	}
	auto path = model.Path(base, table, using_relationships);
	for (idx_t i = 0; i < path.size(); i++) {
		if (model.relationships[path[i].relationship].is_range) {
			return RangeLookup(path, i, table, column);
		}
	}
	return ColumnRef(column, Ensure(table));
}

unique_ptr<ParsedExpression> SemanticJoinScope::ReferencingKey(const SemanticRelationship &rel, idx_t c) {
	auto member = rel.from_members.empty() ? DConstants::INVALID_INDEX : rel.from_members[c];
	if (member == DConstants::INVALID_INDEX) {
		return ColumnRef(rel.from_columns[c], Ensure(rel.from_table));
	}
	return RowValue(*SemanticMarkers::Member(member), rel.from_table);
}

unique_ptr<ParsedExpression> SemanticJoinScope::RowValue(const ParsedExpression &expr, idx_t context) {
	auto ref = SemanticMarkers::Classify(expr);
	unique_ptr<ParsedExpression> result;
	if (ref.Is(SemanticRefKind::COLUMN)) {
		result = ColumnReference(ref.index, ref.column, model.TimeReader(context));
	} else if (ref.Is(SemanticRefKind::MEMBER)) {
		auto &member = model.members[ref.index];
		result = RowValue(*member.resolved, member.table);
	} else {
		result = expr.Copy();
		ParsedExpressionIterator::EnumerateChildren(
		    *result, [&](unique_ptr<ParsedExpression> &child) { child = RowValue(*child, context); });
		return result;
	}
	result->SetAlias(expr.GetAlias());
	return result;
}

unique_ptr<ParsedExpression> SemanticJoinScope::TimeColumn(idx_t spine, idx_t reader) {
	auto edge =
	    reader == DConstants::INVALID_INDEX ? model.TimeEdge(base, using_relationships) : model.TimeEdge(reader);
	auto &rel = model.relationships[edge.relationship];
	auto &from = model.tables[rel.from_table];
	auto &column = rel.from_columns[0];
	return SemanticTimeSpineDay(ColumnReference(rel.from_table, column), from.column_types[from.columns.at(column)]);
}

//! (SELECT <column> FROM <range table> [joins] WHERE (start IS NULL OR key >= start) AND (end IS NULL OR key < end))
unique_ptr<ParsedExpression> SemanticJoinScope::RangeLookup(const vector<SemanticEdge> &path, idx_t range_at,
                                                            idx_t table, const string &column) {
	auto source = range_at == 0 ? base : path[range_at - 1].target;
	auto &rel = model.relationships[path[range_at].relationship];
	auto source_alias = Ensure(source);
	auto range_table = path[range_at].target;
	SemanticJoinScope inner(model, aliases, range_table, using_relationships, aliases.NestedPrefix(), sources,
	                        dependencies);
	inner.depth = depth + 1;
	if (dependencies) {
		dependencies->Unsupported("relationship \"" + rel.name + "\" is a range relationship");
	}
	auto value = inner.ColumnReference(table, column);
	auto range_alias = inner.AliasOf(range_table);
	auto bound = [&](const string &bound_column, ExpressionType comparison) {
		auto open =
		    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NULL, ColumnRef(bound_column, range_alias));
		auto compare =
		    Compare(comparison, ColumnRef(rel.from_columns[0], source_alias), ColumnRef(bound_column, range_alias));
		return make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(open), std::move(compare));
	};
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(std::move(value));
	node->from_table = inner.BuildFrom();
	vector<unique_ptr<ParsedExpression>> conditions;
	// Open bounds remove limits on known values; they do not turn a NULL referencing value into a match.
	conditions.push_back(make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL,
	                                                   ColumnRef(rel.from_columns[0], source_alias)));
	conditions.push_back(bound(rel.range_start, ExpressionType::COMPARE_GREATERTHANOREQUALTO));
	conditions.push_back(bound(rel.range_end, ExpressionType::COMPARE_LESSTHAN));
	node->where_clause = AndAll(std::move(conditions));
	return MakeScalarSubquery(std::move(node));
}

unique_ptr<TableRef> SemanticJoinScope::BuildFrom() const {
	auto result = Source(base);
	result->alias = Identifier(AliasOf(base));
	for (auto &join : joins) {
		auto &rel = model.relationships[join.edge.relationship];
		auto &parent_columns = join.edge.reversed ? rel.to_columns : rel.from_columns;
		auto &child_columns = join.edge.reversed ? rel.from_columns : rel.to_columns;
		vector<unique_ptr<ParsedExpression>> conditions;
		for (idx_t c = 0; c < parent_columns.size(); c++) {
			// ASOF: the latest row of the referenced table at or before the referencing value
			auto comparison =
			    c == rel.asof_index ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_EQUAL;
			auto parent = c < join.member_keys.size() && join.member_keys[c]
			                  ? join.member_keys[c]->Copy()
			                  : ColumnRef(parent_columns[c], AliasOf(join.parent_table));
			conditions.push_back(
			    Compare(comparison, std::move(parent), ColumnRef(child_columns[c], AliasOf(join.table))));
		}
		auto join_ref =
		    make_uniq<JoinRef>(rel.asof_index != DConstants::INVALID_INDEX ? JoinRefType::ASOF : JoinRefType::REGULAR);
		join_ref->type = JoinType::LEFT;
		join_ref->left = std::move(result);
		join_ref->right = Source(join.table);
		join_ref->right->alias = Identifier(AliasOf(join.table));
		join_ref->condition = AndAll(std::move(conditions));
		result = std::move(join_ref);
	}
	return result;
}

} // namespace duckdb
