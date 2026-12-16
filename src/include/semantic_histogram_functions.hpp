//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_histogram_functions.hpp
//
// Internal functions merging MAP(K, UBIGINT) histograms (the output of `histogram`) key by key: the aggregates
// __sv_histogram_merge and __sv_histogram_distinct (the number of keys of the merge) and the scalar
// __sv_histogram_add. Materializations store histogram(x) / count(DISTINCT x) states and maintain and roll them up
// with these.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

void RegisterSemanticHistogramFunctions(ExtensionLoader &loader);

} // namespace duckdb
