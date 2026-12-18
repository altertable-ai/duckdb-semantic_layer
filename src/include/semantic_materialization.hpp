//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_materialization.hpp
//
// Materializations: cached aggregation blocks of a semantic view at a chosen
// grain. A materialization stores, per group of its dimensions, the *state*
// of every aggregate of its metrics (SUM -> sum + count, AVG -> sum + count,
// ...), so that queries at the same or a coarser grain can be answered from
// it, and source changes can be applied to it incrementally.
//
// The semantic side (what is aggregated, at what grain, which queries can use
// it) lives here; what changed in the sources comes from
// semantic_change_tracking.hpp.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/mutex.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "semantic_change_tracking.hpp"
#include "semantic_query_compiler.hpp"
#include "semantic_time_buckets.hpp"
#include "semantic_time_zone.hpp"

namespace duckdb {

class SemanticModel;
class SemanticMaterialization;

//! How the state of an aggregate is stored, rolled up to a coarser grain and maintained
enum class SemanticAggregateKind : uint8_t {
	//! state: sum, count of non-NULL arguments (the sum becomes NULL when the count drops to 0)
	SUM,
	//! state: count (COUNT(x) / COUNT(*))
	COUNT,
	//! state: sum, count of non-NULL arguments
	AVG,
	//! state: min / max; inserts are merged, groups that lose rows are recomputed
	MIN,
	MAX,
	//! state: the aggregate (arg_min(v, k)) and the extreme ordering key of the rows it considers (v and k not NULL);
	//! inserts are merged, groups that lose rows are recomputed
	MIN_BY,
	MAX_BY,
	//! any other aggregate (DISTINCT, ORDER BY, median, ...): stored as is, cannot be rolled up, recomputed per group
	OPAQUE
};

string SemanticAggregateKindToString(SemanticAggregateKind kind);

//! An aggregate of a materialized block and its state columns (<prefix>_sum, <prefix>_cnt, <prefix>_min, ...)
struct SemanticMaterializedAtom {
	//! The atom (aggregate call and metric context): a query atom equal to it reads this state
	SemanticAtom atom;
	SemanticAggregateKind kind;
	//! Result type of the aggregate
	LogicalType type;
	string prefix;

	SemanticMaterializedAtom() = default;
	SemanticMaterializedAtom(const SemanticMaterializedAtom &) = delete;
	SemanticMaterializedAtom &operator=(const SemanticMaterializedAtom &) = delete;
	SemanticMaterializedAtom(SemanticMaterializedAtom &&) noexcept = default;
	SemanticMaterializedAtom &operator=(SemanticMaterializedAtom &&) noexcept = default;

	//! The state columns, in table order
	vector<string> StateColumns() const;
};

//! One physical table: the atoms of a materialization aggregated over the same home table
struct SemanticMaterializedBlock {
	idx_t home;
	vector<idx_t> using_relationships;
	vector<SemanticMaterializedAtom> atoms;
	//! Logical tables the block reads (home, tables on the join paths of its dimensions and arguments)
	set<idx_t> tables;
	//! Logical tables read by nested aggregations, and those of them maintainable incrementally (direct child tables
	//! aggregating their own columns)
	set<idx_t> nested_tables;
	vector<SemanticChildDependency> children;
	bool dependencies_complete = true;
	//! Its stored dimensions that are time buckets (SemanticTimeBucket), in dimension order: its builds cluster its
	//! rows by one, and reads serve range filters and coarser buckets from them
	vector<SemanticTimeBucket> time_buckets;

	SemanticMaterializedBlock() = default;
	SemanticMaterializedBlock(const SemanticMaterializedBlock &) = delete;
	SemanticMaterializedBlock &operator=(const SemanticMaterializedBlock &) = delete;
	SemanticMaterializedBlock(SemanticMaterializedBlock &&) noexcept = default;
	SemanticMaterializedBlock &operator=(SemanticMaterializedBlock &&) noexcept = default;

	//! Every logical table whose changes can change the block
	set<idx_t> SourceTables() const {
		auto result = tables;
		result.insert(nested_tables.begin(), nested_tables.end());
		return result;
	}

	//! The stored dimension its builds cluster its rows by, so that a filter on it (a range read, see
	//! semantic_time_buckets.hpp) skips the files and row groups outside its values: the first stored time bucket in
	//! UTC, else the first in another zone; invalid without one
	optional_idx SortDimension() const {
		for (auto &bucket : time_buckets) {
			if (bucket.IsUtc()) {
				return bucket.dimension;
			}
		}
		return time_buckets.empty() ? optional_idx() : optional_idx(time_buckets[0].dimension);
	}
};

//! Mutable state of a materialization, shared by the successive models of its semantic view (ALTER)
struct SemanticMaterializationState {
	mutex lock;
	//! Held for the duration of a refresh (refreshes of a materialization are serialized)
	mutex refresh_lock;
	//! Current metadata owner, shared across renamed models and their already-bound refreshes.
	SemanticQualifiedName owner;
	//! Physical location, set by the first build
	string catalog;
	string schema;
	vector<string> tables;
	bool built = false;
	//! A removed state cannot be rebuilt by a refresh that was bound before the DDL transition.
	bool retired = false;
	//! Per DuckLake catalog of the sources, the snapshot the materialization is correct at (empty: untracked)
	map<string, idx_t> watermark;
	//! The watermark stamped on the stored tables that `watermark` was derived from: `watermark` is later when sources
	//! were verified unchanged since. Stored tables stamped differently were refreshed elsewhere (another instance) or
	//! are seen by a transaction older than the last refresh: their own stamp is then their watermark.
	map<string, idx_t> stored_watermark;
	//! When the materialization was last known to be fresh
	timestamp_t verified_at = timestamp_t(0);
	//! Outcome of the last refresh
	string last_refresh;
	string last_refresh_detail;
	//! What the last ADD [OR REPLACE] MATERIALIZATION of this instance did (see SemanticMaterializationChange; empty:
	//! none since the view was created)
	string last_change;
};

//! A materialization of a semantic view: its definition, analyzed against the model (immutable), and its state. Its
//! definition is what its tables hold (`fingerprint`, `storage_catalog`, `storage_schema`: see
//! AdoptMaterializationStates) and its settings, only recorded (see SameSettings).
class SemanticMaterialization {
public:
	string name;
	SemanticRefreshMode refresh_mode;
	//! WAREHOUSE (accepted for compatibility, unused)
	string warehouse;
	//! The grain: the materialization's dimensions (resolved) and the query spec it materializes (dims + metrics)
	SemanticQuerySpec spec;
	idx_t dimension_count;
	//! The names of the dimensions and metrics (members by their display name, other items by their output name):
	//! recorded settings, see SameSettings
	vector<string> dimension_names;
	vector<string> metric_names;
	//! The dimensions and metrics as SEMANTIC_VIEW(...) items querying what is stored (SHOW SEMANTIC MATERIALIZATIONS):
	//! as written, with every reference qualified with its logical table, and their alias
	vector<string> dimension_items;
	vector<string> metric_items;
	vector<SemanticMaterializedBlock> blocks;
	//! Whether the definition allows incremental refresh (the sources are checked when refreshing), and why not
	bool incremental = false;
	string incremental_reason;
	//! Where its tables are stored: a DuckDB database or a DuckLake catalog, and a schema
	string storage_catalog;
	string storage_schema;
	//! What its tables hold (a hash of the queries building them): stored tables with the same fingerprint, at a
	//! known watermark, can be reattached as they are
	string fingerprint;
	//! How its stored values depend on the time setting (the recorded one, see
	//! ParsedSemanticMaterialization::recorded_time_zone), or null when they do not
	unique_ptr<SemanticTimeDependency> time_dependency;

	shared_ptr<SemanticMaterializationState> state;

	//! The fully qualified physical table of block `block`
	string TableName(idx_t block) const;
	//! Whether `other` has the same settings: what its definition records besides what its tables hold (refresh mode,
	//! warehouse, dimension and aggregate names, compared case-insensitively)
	bool SameSettings(const SemanticMaterialization &other) const;
};

//! Analyzes the materializations of a model's definition (called while building the model)
void PlanSemanticMaterializations(ClientContext &context, SemanticModel &model);
//! The materialization of `model` named `name` (case-insensitive), or null
shared_ptr<SemanticMaterialization> FindMaterialization(const SemanticModel &model, const string &name);

//! Reuses the state of the materializations `previous` already had (same name, same stored rows: fingerprint and
//! storage), so that ALTERs keep their tables
void AdoptMaterializationStates(SemanticModel &model, const SemanticModel &previous);

//! What a new definition of a materialization does to it
enum class SemanticMaterializationChange : uint8_t {
	//! not defined before: built
	ADDED,
	//! the same stored rows and settings: kept as it is
	UNCHANGED,
	//! the same stored rows with other settings: its definition is recorded, its tables kept
	REDEFINED,
	//! other stored rows: built, and the previous tables dropped
	REBUILT
};
//! ADDED, UNCHANGED or REPLACED (REDEFINED and REBUILT)
string SemanticMaterializationChangeToString(SemanticMaterializationChange change);
//! The change from `previous` (the materialization of the same name before, if any) to `next`, after
//! AdoptMaterializationStates
SemanticMaterializationChange ClassifyMaterializationChange(optional_ptr<const SemanticMaterialization> previous,
                                                            const SemanticMaterialization &next);

//! A materialization stored for a semantic view, as recorded in its database's metadata
struct SemanticStoredMaterialization {
	string catalog;
	string schema;
	vector<string> tables;
	SemanticQualifiedName view;
	string name;
};
//! Adds to `model` (being created) the materializations stored for its view in the attached databases that it does not
//! define yet: reattached as they are when their definition did not change, else to be rebuilt by the next refresh.
//! Searched databases: the view's own (the default storage), those its logical tables read, and those storing the
//! materializations of `existing` (the view being replaced). Returns those that no longer apply to the view (their
//! tables are dropped once the view is created).
vector<SemanticStoredMaterialization> RestoreSemanticMaterializations(ClientContext &context, SemanticModel &model,
                                                                      optional_ptr<const SemanticModel> existing);
//! Storage changes of a DDL registry transition from `before` to `after` (null: none), staged before it is
//! published: the placeholder is changed after all storage operations have succeeded, and before their transactions
//! commit. Each database's changes commit in their own transaction, those of the databases where materializations are
//! built first: a failure between two commits leaves the previous tables in place. In-flight refreshes of states
//! `after` does not share are retired.
//!
//! CREATE: the materializations of `after` were restored from the stored records (RestoreSemanticMaterializations),
//! which are the truth: only `obsolete` is dropped. Nothing else is written, so that read-only storage can be
//! reattached, also after another instance replaced a materialization of the previous definition.
void ApplyRestoredMaterializations(ClientContext &context, const shared_ptr<SemanticModel> &before,
                                   const shared_ptr<SemanticModel> &after,
                                   const vector<SemanticStoredMaterialization> &obsolete,
                                   const std::function<void()> &placeholder);
//! ALTER and DROP: `after` is `before` edited (null: dropped). Drops the materializations whose state it does not
//! share, builds the added and rebuilt ones, records the definition of the redefined ones (see
//! ClassifyMaterializationChange) and follows a rename.
void ApplyEditedMaterializations(ClientContext &context, const shared_ptr<SemanticModel> &before,
                                 const shared_ptr<SemanticModel> &after, const std::function<void()> &placeholder);

//! Brings a materialization up to date; returns a description of what was done
string RefreshSemanticMaterialization(ClientContext &context, const SemanticModel &model,
                                      const SemanticMaterialization &materialization, SemanticRefreshMode mode);
//! Rows inserted into the home table of a block since the snapshot the materialization is correct at: a query reads
//! the stored states merged with those of the inserted rows (DuckLake snapshots `from` + 1 to `to`)
struct SemanticMaterializationTail {
	SemanticSourceTable source;
	idx_t from;
	idx_t to;
};

//! Whether a materialization can currently answer queries, and why not
struct SemanticMaterializationStatus {
	bool usable = false;
	string reason;
	//! Per block (index) read with the rows inserted since its snapshot
	map<idx_t, SemanticMaterializationTail> tails;
};
//! Whether an aggregate's state merges the states of other rows (then inserted rows can be merged at query time)
bool SemanticAggregateKindMerges(SemanticAggregateKind kind);
SemanticMaterializationStatus GetMaterializationStatus(ClientContext &context, const SemanticModel &model,
                                                       const SemanticMaterialization &materialization);

//! The materializations a query of `model` may read blocks from (honors the semantic_view_materializations setting)
class SemanticMaterializationMatcher : public SemanticMaterializationProvider {
public:
	SemanticMaterializationMatcher(ClientContext &context, const SemanticModel &model);

	unique_ptr<SemanticMaterializedRead> Find(const SemanticBlockRequest &request, SemanticExpressionCompiler &compiler,
	                                          SemanticAliasGenerator &aliases) override;
	unique_ptr<SemanticMaterializedRead> FindChild(const SemanticAtom &atom,
	                                               const vector<vector<unique_ptr<ParsedExpression>>> &keys,
	                                               SemanticExpressionCompiler &compiler,
	                                               SemanticAliasGenerator &aliases) override;

	//! Whether a block of the query was read from a materialization
	bool UsedMaterialization() const {
		return used;
	}

private:
	//! The materialization's status, checked once per query
	const SemanticMaterializationStatus &Status(const SemanticMaterialization &materialization);
	//! The first read `match` (materialization, block index, its stored dimensions as `block` reads them) finds in a
	//! stored block of `home` and `using_relationships` whose rows are fresh, of stored aggregates only; else the
	//! first deriving some
	template <class FUNC>
	unique_ptr<SemanticMaterializedRead> FirstRead(idx_t home, const vector<idx_t> &using_relationships,
	                                               const SemanticBlockKey &block, FUNC match);
	//! The instants the rows read from block `block` hold in the column of its time bucket `bucket`: bounded by the
	//! statistics of their stored bucket column, and of the column's table for the rows inserted since
	//! (SemanticMaterializationTail); not known (infinite) when they are not
	SemanticInstantRange StoredInstants(const SemanticMaterialization &materialization, idx_t block,
	                                    const SemanticTimeBucket &bucket);
	//! The time buckets of block `block` as a query with the conjuncts `expanded_conjuncts` (which must outlive them)
	//! reads them
	unique_ptr<SemanticStoredTimes> StoredTimes(const SemanticMaterialization &materialization, idx_t block,
	                                            const vector<unique_ptr<ParsedExpression>> &expanded_conjuncts);
	//! The stored rows of block `block` (with the states of the rows inserted since, see SemanticMaterializationTail).
	//! With `range`, those of its whole buckets, and the states of the rows of its partial buckets from the sources.
	unique_ptr<TableRef> StoredRows(const SemanticMaterialization &materialization, idx_t block, const string &alias,
	                                optional_ptr<const SemanticTimeRange> range = nullptr);

	ClientContext &context;
	const SemanticModel &model;
	bool enabled;
	//! The materializations, the coarsest first: they have the fewest groups to aggregate
	vector<shared_ptr<SemanticMaterialization>> candidates;
	bool used = false;
	map<const SemanticMaterialization *, SemanticMaterializationStatus> status_cache;
};

//! The extension setting that enables reading materializations
static constexpr const char *SEMANTIC_VIEW_MATERIALIZATIONS_SETTING = "semantic_view_materializations";

} // namespace duckdb
