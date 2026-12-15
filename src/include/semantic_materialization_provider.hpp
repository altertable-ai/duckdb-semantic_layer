//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_materialization_provider.hpp
//
// What the query compilers ask of materializations: a block of a query, or a
// child aggregation, read from stored rows (semantic_materialization.hpp
// implements it).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/parser/tableref.hpp"
#include "semantic_analysis.hpp"

namespace duckdb {

class SemanticExpressionCompiler;
struct SemanticAliasGenerator;

//! A block of a query to read from a materialization
struct SemanticBlockRequest {
	const SemanticBlockKey &block;
	//! The block's atoms: all must be stored
	vector<const SemanticAtom *> atoms;
	//! The query's dimensions and filter (resolved), computed from the stored rows
	vector<const ParsedExpression *> dimensions;
	optional_ptr<const ParsedExpression> where;
};

//! What is read from a materialization: SELECT <dimensions>, <aggregates> FROM table WHERE where GROUP BY
struct SemanticMaterializedRead {
	unique_ptr<TableRef> table;
	//! Per requested dimension (or key), its expression over the table's columns
	vector<unique_ptr<ParsedExpression>> dimensions;
	//! The query's filter over the table's columns, or null
	unique_ptr<ParsedExpression> where;
	//! Per requested atom, the aggregate computing it from the stored state
	vector<unique_ptr<ParsedExpression>> aggregates;
};

//! Materializations a query may read from. Expressions a materialization does not store, of the tables joined back to
//! the stored rows, are compiled with `compiler`, in scopes aliased by `aliases` (those of the query being compiled).
class SemanticMaterializationProvider {
public:
	virtual ~SemanticMaterializationProvider() = default;
	//! A fresh materialization holding the request's atoms at a grain from which its dimensions and filter can be
	//! computed; nullptr when there is none
	virtual unique_ptr<SemanticMaterializedRead> Find(const SemanticBlockRequest &request,
	                                                  SemanticExpressionCompiler &compiler,
	                                                  SemanticAliasGenerator &aliases) = 0;
	//! A fresh materialization holding `atom`, a child aggregation (aggregating the rows of atom.home that belong to a
	//! row of another table), at a grain from which one of the `keys` alternatives (row-level expressions identifying
	//! that row) can be computed. The read's dimensions are the keys, its only aggregate the atom's value per key.
	virtual unique_ptr<SemanticMaterializedRead> FindChild(const SemanticAtom &atom,
	                                                       const vector<vector<unique_ptr<ParsedExpression>>> &keys,
	                                                       SemanticExpressionCompiler &compiler,
	                                                       SemanticAliasGenerator &aliases) = 0;
};

} // namespace duckdb
