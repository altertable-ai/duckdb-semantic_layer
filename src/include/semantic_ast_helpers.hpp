//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_ast_helpers.hpp
//
// Small builders for the DuckDB parser AST nodes the compiler emits.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {

inline unique_ptr<ParsedExpression> ColumnRef(const string &column, const string &table = string()) {
	return table.empty() ? make_uniq<ColumnRefExpression>(Identifier(column))
	                     : make_uniq<ColumnRefExpression>(Identifier(column), Identifier(table));
}

//! The value of a constant expression
inline Value ConstantValue(const ParsedExpression &expr) {
	return expr.Cast<ConstantExpression>().GetLiteral().ToValue();
}

//! The positional arguments of a function call
inline idx_t ArgumentCount(const FunctionExpression &function) {
	return function.GetArguments().size();
}
inline const ParsedExpression &Argument(const FunctionExpression &function, idx_t index) {
	return function.GetArguments()[index].GetExpression();
}
inline unique_ptr<ParsedExpression> &ArgumentMutable(FunctionExpression &function, idx_t index) {
	return function.GetArgumentsMutable()[index].GetExpressionMutable();
}

//! Whether a call orders its arguments (an ordered aggregate: string_agg(x ORDER BY y), ...)
inline bool HasOrderBy(const FunctionExpression &function) {
	return function.OrderBy() && !function.OrderBy()->orders.empty();
}

//! `expr` when it is a plain call name(<arguments>), with `arguments` positional arguments: not an operator, with no
//! DISTINCT, FILTER or ORDER BY; else null
inline optional_ptr<const FunctionExpression> PlainCall(const ParsedExpression &expr, const char *name,
                                                        idx_t arguments) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return nullptr;
	}
	auto &function = expr.Cast<FunctionExpression>();
	if (function.IsOperator() || function.Distinct() || function.Filter() || HasOrderBy(function) ||
	    ArgumentCount(function) != arguments ||
	    !StringUtil::CIEquals(function.FunctionName().GetIdentifierName(), name)) {
		return nullptr;
	}
	return &function;
}

//! name(children...), or an operator such as "-" when `is_operator`
inline unique_ptr<ParsedExpression> Call(const string &name, vector<unique_ptr<ParsedExpression>> children,
                                         bool is_operator = false) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(children), nullptr, nullptr, false, is_operator);
}

//! left <op> right, with an operator such as "+" or "-"
inline unique_ptr<ParsedExpression> BinaryOperator(const string &op, unique_ptr<ParsedExpression> left,
                                                   unique_ptr<ParsedExpression> right) {
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(std::move(left));
	children.push_back(std::move(right));
	return Call(op, std::move(children), true);
}

//! CASE WHEN condition THEN then ELSE otherwise END
inline unique_ptr<ParsedExpression> Case(unique_ptr<ParsedExpression> condition, unique_ptr<ParsedExpression> then,
                                         unique_ptr<ParsedExpression> otherwise) {
	auto result = make_uniq<CaseExpression>();
	CaseCheck check;
	check.when_expr = std::move(condition);
	check.then_expr = std::move(then);
	result->CaseChecksMutable().push_back(std::move(check));
	result->ElseMutable() = std::move(otherwise);
	return std::move(result);
}

//! `expr` with every subtree equal to `from` replaced by a copy of `to`
inline unique_ptr<ParsedExpression> Substitute(const ParsedExpression &expr, const ParsedExpression &from,
                                               const ParsedExpression &to) {
	if (expr.Equals(from)) {
		return to.Copy();
	}
	auto result = expr.Copy();
	ParsedExpressionIterator::EnumerateChildren(
	    *result, [&](unique_ptr<ParsedExpression> &child) { child = Substitute(*child, from, to); });
	return result;
}

inline unique_ptr<ParsedExpression> Compare(ExpressionType type, unique_ptr<ParsedExpression> left,
                                            unique_ptr<ParsedExpression> right) {
	return make_uniq<ComparisonExpression>(type, std::move(left), std::move(right));
}

//! Conjunction of `conditions`; nullptr when empty
inline unique_ptr<ParsedExpression> AndAll(vector<unique_ptr<ParsedExpression>> conditions) {
	unique_ptr<ParsedExpression> result;
	for (auto &condition : conditions) {
		result = result ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(result),
		                                                   std::move(condition))
		                : std::move(condition);
	}
	return result;
}

//! Disjunction of `conditions`; nullptr when empty
inline unique_ptr<ParsedExpression> OrAll(vector<unique_ptr<ParsedExpression>> conditions) {
	unique_ptr<ParsedExpression> result;
	for (auto &condition : conditions) {
		result = result ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(result),
		                                                   std::move(condition))
		                : std::move(condition);
	}
	return result;
}

//! Top-level AND conjuncts of `expr` (pointers into it)
inline void SplitConjuncts(const ParsedExpression &expr, vector<const ParsedExpression *> &conjuncts) {
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		for (auto &child : expr.Cast<ConjunctionExpression>().GetChildren()) {
			SplitConjuncts(*child, conjuncts);
		}
		return;
	}
	conjuncts.push_back(&expr);
}

inline unique_ptr<SelectStatement> MakeSelectStatement(unique_ptr<QueryNode> node) {
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	return statement;
}

inline unique_ptr<TableRef> MakeSubqueryRef(unique_ptr<QueryNode> node, const string &alias) {
	return make_uniq<SubqueryRef>(MakeSelectStatement(std::move(node)), Identifier(alias));
}

//! UNION ALL BY NAME of `children` (the only one, when there is one)
inline unique_ptr<QueryNode> UnionAllByName(vector<unique_ptr<QueryNode>> children) {
	if (children.size() == 1) {
		return std::move(children[0]);
	}
	auto result = make_uniq<SetOperationNode>();
	result->setop_type = SetOperationType::UNION_BY_NAME;
	result->setop_all = true;
	result->children = std::move(children);
	return std::move(result);
}

inline unique_ptr<ParsedExpression> MakeScalarSubquery(unique_ptr<QueryNode> node) {
	auto subquery = make_uniq<SubqueryExpression>();
	subquery->GetSubqueryTypeMutable() = SubqueryType::SCALAR;
	subquery->SubqueryMutable() = MakeSelectStatement(std::move(node));
	return std::move(subquery);
}

//! GROUP BY every expression in node.groups.group_expressions (a single grouping set)
inline void GroupByAll(SelectNode &node) {
	if (node.groups.group_expressions.empty()) {
		return;
	}
	GroupingSet set;
	for (idx_t i = 0; i < node.groups.group_expressions.size(); i++) {
		set.insert(ProjectionIndex(i));
	}
	node.groups.grouping_sets.push_back(std::move(set));
}

//! `expr` as SQL, for messages: COUNT(*) as written rather than as the parser's count_star()
inline string DisplayText(const ParsedExpression &expr) {
	return StringUtil::Replace(expr.ToString(), "count_star()", "count(*)");
}

//! The lambda parameters in scope while walking an expression (`lambda x: ...`; the deprecated `x -> ...` is read
//! as columns, like the JSON arrow operator it is ambiguous with)
class LambdaScopes {
public:
	//! Brings the parameters of `expr` (when it is a lambda) into scope until destroyed
	class Guard {
	public:
		Guard(LambdaScopes &scopes, const ParsedExpression &expr) : scopes(scopes) {
			if (expr.GetExpressionClass() != ExpressionClass::LAMBDA ||
			    expr.Cast<LambdaExpression>().GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
				return;
			}
			string error;
			case_insensitive_set_t parameters;
			for (auto &parameter : expr.Cast<LambdaExpression>().ExtractColumnRefExpressions(error)) {
				parameters.insert(parameter.get().Cast<ColumnRefExpression>().GetColumnName().GetIdentifierName());
			}
			scopes.scopes.push_back(std::move(parameters));
			pushed = true;
		}
		~Guard() {
			if (pushed) {
				scopes.scopes.pop_back();
			}
		}
		Guard(const Guard &) = delete;
		Guard &operator=(const Guard &) = delete;

	private:
		LambdaScopes &scopes;
		bool pushed = false;
	};

	//! Whether `expr` is a reference to a lambda parameter in scope
	bool IsParameter(const ParsedExpression &expr) const {
		if (scopes.empty() || expr.GetExpressionClass() != ExpressionClass::COLUMN_REF) {
			return false;
		}
		auto &colref = expr.Cast<ColumnRefExpression>();
		if (colref.IsQualified()) {
			return false;
		}
		for (auto &scope : scopes) {
			if (scope.count(colref.GetColumnName().GetIdentifierName())) {
				return true;
			}
		}
		return false;
	}

private:
	vector<case_insensitive_set_t> scopes;
};

} // namespace duckdb
