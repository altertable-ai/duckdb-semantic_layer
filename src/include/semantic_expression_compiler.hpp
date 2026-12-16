#pragma once

#include "semantic_analysis.hpp"
#include "semantic_join_scope.hpp"
#include "semantic_materialization_provider.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"

namespace duckdb {

//! Rewrites what a row-level expression reads, while SemanticExpressionCompiler compiles it (identity by default)
class SemanticColumnMap {
public:
	virtual ~SemanticColumnMap() = default;
	//! `compiled`: the reference to column `column` of logical table `table`
	virtual unique_ptr<ParsedExpression> Column(idx_t table, const string &column,
	                                            unique_ptr<ParsedExpression> compiled) {
		return compiled;
	}
	//! `compiled`: a value whose column reads the map does not see: a child aggregation (correlated scalar subquery, or
	//! an expression over several), or a dimension read through a many-to-many bridge
	virtual unique_ptr<ParsedExpression> Opaque(unique_ptr<ParsedExpression> compiled) {
		return compiled;
	}
};

class SemanticExpressionCompiler {
public:
	//! `materializations`: those child aggregations of a query may be read from. Null (always read from the sources)
	//! when compiling the queries of a materialization, which track the sources they read.
	SemanticExpressionCompiler(const SemanticModel &model, SemanticAnalyzer &analyzer,
	                           optional_ptr<SemanticMaterializationProvider> materializations = nullptr)
	    : model(model), analyzer(analyzer), materializations(materializations) {
	}
	//! A row-level expression, evaluated per row of `scope`'s base in the row context of `context_table`
	unique_ptr<ParsedExpression> Row(const ParsedExpression &expr, SemanticJoinScope &scope, idx_t context_table,
	                                 const string &what);
	//! A query dimension or WHERE condition (view level) whose column reads and child aggregations go through `map`
	unique_ptr<ParsedExpression> MappedRow(const ParsedExpression &expr, SemanticJoinScope &scope, const string &what,
	                                       SemanticColumnMap &map);
	//! Whether `expr` is a call to an aggregate function (or to a macro whose body aggregates)
	bool IsAggregate(const ParsedExpression &expr) {
		return analyzer.IsAggregate(expr);
	}
	//! A query dimension or WHERE condition in an aggregation block: Row() with the column reads shifted by the block's
	//! `offsets` (SemanticModel::offsets). The block's aggregates, FILTERs and NON ADDITIVE BY are not shifted.
	unique_ptr<ParsedExpression> ShiftedRow(const ParsedExpression &expr, SemanticJoinScope &scope, const string &what,
	                                        const vector<idx_t> &offsets);
	unique_ptr<ParsedExpression> Aggregate(const SemanticAtom &atom, SemanticJoinScope &scope, const string &what);

	template <class FUNC>
	static unique_ptr<ParsedExpression> ReplaceAtoms(const ParsedExpression &expr, FUNC replacement) {
		auto ref = SemanticMarkers::Classify(expr);
		if (ref.Is(SemanticRefKind::ATOM)) {
			auto result = replacement(ref.index);
			result->SetAlias(expr.GetAlias());
			return result;
		}
		auto result = expr.Copy();
		ParsedExpressionIterator::EnumerateChildren(
		    *result, [&](unique_ptr<ParsedExpression> &child) { child = ReplaceAtoms(*child, replacement); });
		return result;
	}

private:
	unique_ptr<ParsedExpression> CompileRow(const ParsedExpression &expr, SemanticJoinScope &scope, idx_t context_table,
	                                        const string &what, SemanticColumnMap &map);
	void CheckNoMetricArgument(const FunctionExpression &aggregate, const string &what);
	//! The last hop of a child aggregation, into the row of `context` its rows (of `source`) belong to
	struct ChildHop {
		idx_t source;
		idx_t context;
		const SemanticRelationship &rel;
		bool reversed;

		const vector<string> &ChildColumns() const {
			return reversed ? rel.to_columns : rel.from_columns;
		}
		const vector<string> &ParentColumns() const {
			return reversed ? rel.from_columns : rel.to_columns;
		}
		//! The key of the current row of `context`, in `outer`
		vector<unique_ptr<ParsedExpression>> ParentKeys(SemanticJoinScope &outer) const;
	};

	unique_ptr<ParsedExpression> ChildAggregate(const SemanticAtom &atom, idx_t context, SemanticJoinScope &outer,
	                                            const string &what);
	//! SELECT <aggregate> of a child aggregation: over its rows read from the sources, recording them in the outer
	//! scope's dependencies
	unique_ptr<SelectNode> SourceChildAggregate(const SemanticAtom &atom, SemanticJoinScope &outer,
	                                            const vector<SemanticEdge> &path, const ChildHop &hop,
	                                            const string &what);
	//! SELECT <aggregate> of a child aggregation read from a materialization, or null
	unique_ptr<SelectNode> MaterializedChildAggregate(const SemanticAtom &atom, SemanticJoinScope &outer,
	                                                  const ChildHop &hop);

	const SemanticModel &model;
	SemanticAnalyzer &analyzer;
	optional_ptr<SemanticMaterializationProvider> materializations;
};

} // namespace duckdb
