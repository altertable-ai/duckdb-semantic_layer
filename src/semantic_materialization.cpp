#include "semantic_definition_exception.hpp"
#include "semantic_materialization.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "semantic_ast_helpers.hpp"
#include "semantic_catalog_lookup.hpp"
#include "semantic_change_tracking.hpp"
#include "semantic_markers.hpp"
#include "semantic_materialization_internal.hpp"
#include "semantic_materialization_storage.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Planning
//===--------------------------------------------------------------------===//
string SemanticMaterialization::TableName(idx_t block) const {
	return QuoteIdentifier(state->catalog) + "." + QuoteIdentifier(state->schema) + "." +
	       QuoteIdentifier(state->tables[block]);
}

//! The time setting the stored values are computed in, when they depend on it (`reason`, in a session with one): the
//! recorded one, else the definition's TIME_ZONE or the session's, in the session's Calendar
static unique_ptr<SemanticTimeDependency>
ResolveTimeDependency(ClientContext &context, const ParsedSemanticMaterialization &parsed, string reason) {
	auto session = GetSessionTimeSetting(context);
	if (reason.empty() || session.Empty()) {
		return nullptr;
	}
	auto result = make_uniq<SemanticTimeDependency>();
	auto &setting = result->setting;
	setting.time_zone = !parsed.recorded_time_zone.empty() ? parsed.recorded_time_zone
	                    : !parsed.time_zone.empty()        ? parsed.time_zone
	                                                       : session.time_zone;
	setting.calendar = !parsed.recorded_calendar.empty() ? parsed.recorded_calendar : session.calendar;
	result->reason = std::move(reason);
	return result;
}

//! `expr`, resolved, with its member and column markers written back as references qualified with their logical table
//! (a derived metric has none): a semantic query of the view resolves them to the same members and columns, as a
//! qualified name is never ambiguous and a column is resolved as one only when its table has no member of its name
static unique_ptr<ParsedExpression> QualifyReferences(const SemanticModel &model, unique_ptr<ParsedExpression> expr) {
	auto ref = SemanticMarkers::Classify(*expr);
	vector<string> names;
	if (ref.Is(SemanticRefKind::MEMBER)) {
		auto &member = model.members[ref.index];
		if (!member.IsDerived()) {
			names.push_back(model.tables[member.table].name);
		}
		names.push_back(member.Name());
	} else if (ref.Is(SemanticRefKind::COLUMN)) {
		names = {model.tables[ref.index].name, ref.column};
	}
	if (!names.empty()) {
		return make_uniq<ColumnRefExpression>(StringsToIdentifiers(names));
	}
	ParsedExpressionIterator::EnumerateChildren(
	    *expr, [&](unique_ptr<ParsedExpression> &child) { child = QualifyReferences(model, std::move(child)); });
	return expr;
}

//! The item of SEMANTIC_VIEW(...) that queries what `resolved` (resolved from `parsed`) stores: its members, columns
//! and alias, as written, with every reference qualified (an unqualified name may resolve to another member, or be
//! ambiguous)
static string QueryableItem(const SemanticModel &model, const ParsedSemanticQueryItem &parsed,
                            const SemanticQueryItem &resolved) {
	if (!parsed.expression) {
		// a wildcard resolves to member markers
		return QualifyReferences(model, resolved.resolved->Copy())->ToString();
	}
	SemanticResolveContext context;
	context.allow_private = false;
	context.in_query = true;
	auto result = QualifyReferences(model, model.Resolve(*parsed.expression, context))->ToString();
	if (!parsed.alias.empty()) {
		result += " AS " + SQLIdentifier::ToString(parsed.alias);
	}
	return result;
}

shared_ptr<SemanticMaterialization> PlanSemanticMaterialization(ClientContext &context, SemanticModel &model,
                                                                ParsedSemanticMaterialization &parsed) {
	auto what = "Invalid materialization \"" + parsed.name + "\"";
	SemanticQueryCompiler compiler(model, context);
	SemanticAnalyzer analyzer(model, context);
	vector<idx_t> item_sources;
	auto resolved = compiler.Resolve(parsed.items, nullptr, item_sources);
	auto result = make_shared_ptr<SemanticMaterialization>();
	result->name = parsed.name;
	result->refresh_mode = parsed.refresh_mode;
	result->warehouse = parsed.warehouse;
	result->spec.transforms = resolved.transforms;
	// dimensions first: they are the first columns of every block table
	for (auto kind : {SemanticMemberKind::DIMENSION, SemanticMemberKind::METRIC}) {
		for (idx_t i = 0; i < resolved.items.size(); i++) {
			auto &item = resolved.items[i];
			if (item.kind != kind) {
				continue;
			}
			auto name = item.output_name;
			auto ref = SemanticMarkers::Classify(*item.resolved);
			if (ref.Is(SemanticRefKind::MEMBER)) {
				name = model.MemberDisplayName(ref.index);
			}
			(kind == SemanticMemberKind::DIMENSION ? result->dimension_names : result->metric_names).push_back(name);
			(kind == SemanticMemberKind::DIMENSION ? result->dimension_items : result->metric_items)
			    .push_back(QueryableItem(model, parsed.items[item_sources[i]], item));
			result->spec.items.push_back(SemanticQueryItem {item.kind, std::move(item.resolved),
			                                                "__sv_m" + to_string(result->spec.items.size())});
			result->spec.items.back().display_name = item.Name();
		}
	}
	result->dimension_count = result->dimension_names.size();
	if (result->metric_names.empty()) {
		throw SemanticDefinitionException("%s: a materialization needs at least one metric", what);
	}
	vector<SemanticBlockPlan> plans;
	try {
		plans = compiler.PlanBlocks(result->spec);
	} catch (SemanticDefinitionException &ex) {
		ErrorData error(ex);
		throw SemanticDefinitionException("%s: %s", what, error.RawMessage());
	} catch (std::exception &ex) {
		ErrorData error(ex);
		throw BinderException("%s: %s", what, error.RawMessage());
	}
	idx_t atom_count = 0;

	for (auto &plan : plans) {
		if (plan.key.non_additive_member != DConstants::INVALID_INDEX) {
			throw SemanticDefinitionException(
			    "%s: semi-additive metric \"%s\" (NON ADDITIVE BY) cannot be materialized", what,
			    model.MemberDisplayName(plan.key.non_additive_member));
		}
		if (!plan.key.offsets.empty()) {
			auto &offset = compiler.Analyzer().Transforms().Offset(plan.key.offsets[0]);
			throw SemanticDefinitionException("%s: a metric uses OFFSET and cannot be materialized (OFFSET (%s BY %s))",
			                                  what, model.MemberDisplayName(offset.dimension),
			                                  offset.interval->ToString());
		}
		if (plan.key.cumulative != DConstants::INVALID_INDEX) {
			auto &cumulative = compiler.Analyzer().Transforms().Cumulative(plan.key.cumulative);
			throw SemanticDefinitionException(
			    "%s: a metric uses CUMULATIVE and cannot be materialized (CUMULATIVE (%s))", what,
			    model.MemberDisplayName(cumulative.dimension));
		}
		SemanticMaterializedBlock block;
		block.home = plan.key.home;
		block.using_relationships = plan.key.using_relationships;
		block.tables = std::move(plan.dependencies.tables);
		block.nested_tables = std::move(plan.dependencies.nested_tables);
		block.children = std::move(plan.dependencies.children);
		block.dependencies_complete = plan.dependencies.complete;
		for (idx_t k = 0; k < plan.atoms.size(); k++) {
			SemanticMaterializedAtom atom;
			atom.kind = ClassifySemanticAggregate(*plan.atoms[k].aggregate, plan.atom_types[k]);
			atom.type = plan.atom_types[k];
			atom.prefix = "s" + to_string(atom_count++);
			atom.atom = std::move(plan.atoms[k]);
			block.atoms.push_back(std::move(atom));
		}
		for (auto &child : block.children) {
			if (block.tables.count(child.table) || !block.tables.count(child.parent)) {
				plan.dependencies.Unsupported("a child aggregation overlaps the block's row joins");
			}
		}
		if (!plan.dependencies.incremental_reason.empty() && result->incremental_reason.empty()) {
			result->incremental_reason = plan.dependencies.incremental_reason;
		}
		result->blocks.push_back(std::move(block));
	}
	for (idx_t b = 0; b < result->blocks.size(); b++) {
		result->blocks[b].time_buckets = SemanticStoredTimeBuckets(model, *result, b);
	}
	// incremental maintenance: every block must read plain many-to-one joins of DuckLake tables, row by row
	result->incremental = result->incremental_reason.empty();
	auto unsupported = [&](const string &reason) {
		if (result->incremental) {
			result->incremental = false;
			result->incremental_reason = reason;
		}
	};
	for (idx_t b = 0; b < result->blocks.size(); b++) {
		auto &block = result->blocks[b];

		for (auto table : block.tables) {
			for (auto &edge : model.Path(block.home, table, block.using_relationships)) {
				auto &rel = model.relationships[edge.relationship];
				if (!rel.IsEquiJoin()) {
					unsupported("relationship \"" + rel.name + "\" is an ASOF or range relationship");
				}
				if (rel.KeyedByMember()) {
					unsupported("relationship \"" + rel.name + "\" is keyed by a dimension");
				}
			}
		}
	}
	SemanticMaterializationSources sources(context, model, *result);
	if (!sources.untracked_reason.empty()) {
		unsupported(sources.untracked_reason);
	}
	// storage: a writable DuckDB database or DuckLake catalog (default: the semantic view's database)
	auto storage = parsed.storage_catalog.empty() ? model.Name().catalog : parsed.storage_catalog;
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(storage));
	if (!catalog) {
		throw BinderException("%s: database \"%s\" does not exist", what, storage);
	}
	if (catalog->IsSystemCatalog() || catalog->IsTemporaryCatalog()) {
		throw BinderException("%s: materializations cannot be stored in the %s database", what,
		                      catalog->GetName().GetIdentifierName());
	}
	if (!SemanticStoresMaterializations(*catalog)) {
		throw BinderException("%s: materializations are stored in DuckDB "
		                      "databases or DuckLake catalogs, not in "
		                      "\"%s\" (%s)",
		                      what, catalog->GetName().GetIdentifierName(), catalog->GetCatalogType());
	}
	result->storage_catalog = catalog->GetName().GetIdentifierName();
	result->storage_schema = parsed.storage_schema.empty() ? SEMANTIC_MATERIALIZATION_SCHEMA : parsed.storage_schema;
	// the fingerprint: the queries that build the tables (same queries, same content at the same snapshots)
	string queries;
	string time_zone_reason;
	for (idx_t b = 0; b < result->blocks.size(); b++) {
		auto &block = result->blocks[b];
		auto states = compiler.CompileStates(result->spec, b, [&](idx_t atom, const FunctionExpression &compiled) {
			return SemanticStateExpressions(block.atoms[atom], compiled);
		});
		queries += states->ToString();
		queries += ";";
		if (time_zone_reason.empty()) {
			time_zone_reason = FindTimeZoneDependency(context, *states);
		}
	}
	result->time_dependency = ResolveTimeDependency(context, parsed, std::move(time_zone_reason));
	if (result->time_dependency) {
		auto &setting = result->time_dependency->setting;
		queries += "TimeZone=" + setting.time_zone + ";Calendar=" + setting.calendar + ";";
		parsed.recorded_time_zone = setting.time_zone;
		parsed.recorded_calendar = setting.calendar;
	}
	result->fingerprint = StringUtil::Format("%016llx", static_cast<uint64_t>(Hash(queries.c_str(), queries.size())));
	result->state = make_shared_ptr<SemanticMaterializationState>();
	return result;
}

void PlanSemanticMaterializations(ClientContext &context, SemanticModel &model) {
	case_insensitive_set_t names;
	for (auto &parsed : model.definition->materializations) {
		if (!names.insert(parsed.name).second) {
			throw BinderException("Invalid semantic view \"%s\": duplicate materialization \"%s\"", model.Name().name,
			                      parsed.name);
		}
		auto materialization = PlanSemanticMaterialization(context, model, parsed);
		model.materializations.push_back(std::move(materialization));
	}
}

shared_ptr<SemanticMaterialization> FindMaterialization(const SemanticModel &model, const string &name) {
	for (auto &materialization : model.materializations) {
		if (StringUtil::CIEquals(materialization->name, name)) {
			return materialization;
		}
	}
	return nullptr;
}

void AdoptMaterializationStates(SemanticModel &model, const SemanticModel &previous) {
	for (auto &materialization : model.materializations) {
		for (auto &old : previous.materializations) {
			if (StringUtil::CIEquals(materialization->name, old->name) &&
			    materialization->fingerprint == old->fingerprint &&
			    StringUtil::CIEquals(materialization->storage_catalog, old->storage_catalog) &&
			    StringUtil::CIEquals(materialization->storage_schema, old->storage_schema)) {
				materialization->state = old->state;
			}
		}
	}
}

static bool SameNames(const vector<string> &a, const vector<string> &b) {
	return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](const string &x, const string &y) {
		       return StringUtil::CIEquals(x, y);
	       });
}

bool SemanticMaterialization::SameSettings(const SemanticMaterialization &other) const {
	return refresh_mode == other.refresh_mode && StringUtil::CIEquals(warehouse, other.warehouse) &&
	       SameNames(dimension_names, other.dimension_names) && SameNames(metric_names, other.metric_names);
}

string SemanticMaterializationChangeToString(SemanticMaterializationChange change) {
	switch (change) {
	case SemanticMaterializationChange::ADDED:
		return "ADDED";
	case SemanticMaterializationChange::UNCHANGED:
		return "UNCHANGED";
	case SemanticMaterializationChange::REDEFINED:
	case SemanticMaterializationChange::REBUILT:
		return "REPLACED";
	}
	throw InternalException("unknown SemanticMaterializationChange");
}

SemanticMaterializationChange ClassifyMaterializationChange(optional_ptr<const SemanticMaterialization> previous,
                                                            const SemanticMaterialization &next) {
	if (!previous) {
		return SemanticMaterializationChange::ADDED;
	}
	if (previous->state != next.state) {
		return SemanticMaterializationChange::REBUILT;
	}
	return previous->SameSettings(next) ? SemanticMaterializationChange::UNCHANGED
	                                    : SemanticMaterializationChange::REDEFINED;
}

//===--------------------------------------------------------------------===//
// Freshness
//===--------------------------------------------------------------------===//
SemanticMaterializationSources::SemanticMaterializationSources(ClientContext &context, const SemanticModel &model,
                                                               const SemanticMaterialization &materialization) {
	set<idx_t> tables;
	for (auto &block : materialization.blocks) {
		complete = complete && block.dependencies_complete;
		auto sources = block.SourceTables();
		tables.insert(sources.begin(), sources.end());
	}
	for (auto table : tables) {
		string reason;
		auto source = ClassifySemanticSource(context, model, table, reason);
		if (!source.Tracked()) {
			complete = false;
			if (untracked_reason.empty()) {
				untracked_reason = std::move(reason);
			}
			continue;
		}
		by_table.emplace(table, source);
		by_catalog[source.catalog].push_back(std::move(source));
	}
}

bool SemanticMaterializationSources::Covers(const map<string, idx_t> &watermark) const {
	if (!complete || watermark.empty() || by_catalog.size() != watermark.size()) {
		return false;
	}
	for (auto &entry : by_catalog) {
		if (!watermark.count(entry.first)) {
			return false;
		}
	}
	return true;
}

namespace {

//! The row changes of a materialization's sources since its watermark, or why its stored rows are stale
struct SourceChanges {
	string stale_reason;
	//! The current snapshot of each catalog
	map<string, idx_t> current;
	//! The sources with row changes (and no other changes)
	map<idx_t, SemanticTableChanges> changed;
};

string SourceChangedReason(const SemanticSourceTable &source) {
	return "source " + source.QualifiedName() + " changed since its last refresh";
}

//! Adopts a stamp newer than the one `state` knows (the stored tables were refreshed by another instance), unless a
//! refresh here changed it meanwhile
void AdoptStoredWatermark(SemanticMaterializationState &state, const map<string, idx_t> &known,
                          const map<string, idx_t> &stamped) {
	if (known.size() != stamped.size()) {
		return;
	}
	for (auto &entry : known) {
		auto other = stamped.find(entry.first);
		if (other == stamped.end() || other->second < entry.second) {
			return;
		}
	}
	lock_guard<mutex> guard(state.lock);
	if (state.stored_watermark == known) {
		state.watermark = stamped;
		state.stored_watermark = stamped;
	}
}

SourceChanges CollectSourceChanges(ClientContext &context, const SemanticMaterializationSources &sources,
                                   const map<string, idx_t> &watermark) {
	SourceChanges result;
	SemanticChangeTracker tracker(context);
	map<string, SemanticCatalogChanges> catalogs;
	for (auto &entry : watermark) {
		auto changes = tracker.CatalogChanges(entry.first, entry.second);
		result.current[entry.first] = changes.current;
		if (changes.current == entry.second) {
			continue;
		}
		if (!changes.available) {
			result.stale_reason = "the changes since its snapshot are no longer available";
			return result;
		}
		catalogs.emplace(entry.first, std::move(changes));
	}
	for (auto &entry : sources.by_table) {
		auto &source = entry.second;
		auto changes = catalogs.find(source.catalog);
		if (changes == catalogs.end()) {
			continue;
		}
		if (changes->second.SchemaChanged(source)) {
			result.stale_reason = SourceChangedReason(source);
			return result;
		}
		auto rows = changes->second.RowChanges(source);
		if (rows.Any()) {
			result.changed[entry.first] = rows;
		}
	}
	return result;
}

//! Whether `context`'s transaction sees snapshot `snapshot` of the catalog of `source`: the snapshots committed after
//! it started are not visible to it, and reading their changes fails
bool SnapshotVisible(ClientContext &context, const SemanticSourceTable &source, idx_t snapshot) {
	BoundAtClause at_clause(Identifier("version"), Value::UBIGINT(snapshot));
	EntryLookupInfo lookup(CatalogType::TABLE_ENTRY, MakeQualifiedName(source.catalog, source.schema, source.table),
	                       at_clause, QueryErrorContext());
	try {
		return Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL) != nullptr;
	} catch (InvalidInputException &) {
		// DuckLake: "No snapshot found at version"
		return false;
	}
}

//! The blocks read with the rows inserted into their home table (SemanticMaterializationTail): those whose only
//! changed source is their home table, which only had rows inserted, and whose states merge, when the stored rows
//! are stamped (their watermark is known as this transaction sees them) and the inserted rows are visible to it.
//! Empty, with `stale_reason`, when another block changed.
map<idx_t, SemanticMaterializationTail> PlanTails(ClientContext &context,
                                                  const SemanticMaterialization &materialization,
                                                  const SemanticMaterializationSources &sources,
                                                  const map<string, idx_t> &watermark, const SourceChanges &changes,
                                                  bool stamped, string &stale_reason) {
	map<idx_t, SemanticMaterializationTail> result;
	for (idx_t b = 0; b < materialization.blocks.size(); b++) {
		auto &block = materialization.blocks[b];
		for (auto table : block.SourceTables()) {
			auto entry = changes.changed.find(table);
			if (entry == changes.changed.end()) {
				continue;
			}
			auto &source = sources.by_table.at(table);
			bool merges = stamped && table == block.home && !entry->second.deleted;
			for (auto &atom : block.atoms) {
				merges = merges && SemanticAggregateKindMerges(atom.kind);
			}
			if (!merges) {
				stale_reason = SourceChangedReason(source);
				return {};
			}
			auto current = changes.current.at(source.catalog);
			if (!SnapshotVisible(context, source, current)) {
				stale_reason =
				    "snapshot " + to_string(current) + " of " + source.catalog + " is not visible in this transaction";
				return {};
			}
			result[b] = SemanticMaterializationTail {source, watermark.at(source.catalog), current};
		}
	}
	return result;
}

} // namespace

SemanticMaterializationStatus GetMaterializationStatus(ClientContext &context, const SemanticModel &model,
                                                       const SemanticMaterialization &materialization) {
	SemanticMaterializationStatus status;
	auto &state = *materialization.state;
	map<string, idx_t> watermark;
	map<string, idx_t> stored_watermark;
	timestamp_t verified_at;
	SemanticStoredStamp stamp;
	{
		lock_guard<mutex> guard(state.lock);
		if (!state.built) {
			status.reason = "it has not been built yet (refresh it)";
			return status;
		}
		// the stored values are computed in the recorded setting: a session with another one reads the sources
		if (materialization.time_dependency) {
			auto session = GetSessionTimeSetting(context);
			auto &dependency = *materialization.time_dependency;
			auto &recorded = dependency.setting;
			if (!StringUtil::CIEquals(session.time_zone, recorded.time_zone)) {
				status.reason = "it stores values computed in time zone " + recorded.time_zone + " (" +
				                dependency.reason + "); this session's TimeZone is " + session.time_zone;
				return status;
			}
			if (!StringUtil::CIEquals(session.calendar, recorded.calendar)) {
				status.reason = "it stores values computed with calendar " + recorded.calendar + " (" +
				                dependency.reason + "); this session's Calendar is " + session.calendar;
				return status;
			}
		}
		watermark = state.watermark;
		stored_watermark = state.stored_watermark;
		verified_at = state.verified_at;
		// a table created by a refresh committed after this transaction started is not visible to it
		auto missing = ReadStoredStamp(context, state.catalog, state.schema, state.tables, stamp);
		if (!missing.empty()) {
			status.reason = "its table " + missing + " is not visible in this transaction";
			return status;
		}
	}
	if (stamp.Stamped()) {
		if (stamp.fingerprint != materialization.fingerprint) {
			status.reason = "its tables were built from another definition (refresh it)";
			return status;
		}
		if (stamp.watermark != stored_watermark) {
			// refreshed by another instance, or seen by a transaction older than the last refresh here: the stored
			// rows are at their stamp
			watermark = stamp.watermark;
			AdoptStoredWatermark(state, stored_watermark, stamp.watermark);
		}
	}
	string stale_reason;
	SemanticMaterializationSources sources(context, model, materialization);
	if (!sources.Covers(watermark)) {
		stale_reason = "its sources are not change-tracked (only DuckLake tables are), so its freshness is unknown";
	} else {
		auto changes = CollectSourceChanges(context, sources, watermark);
		stale_reason = changes.stale_reason;
		if (stale_reason.empty() && changes.changed.empty()) {
			// unchanged sources: the materialization is correct at the current snapshots too
			lock_guard<mutex> guard(state.lock);
			if (state.watermark == watermark) {
				state.watermark = changes.current;
				state.verified_at = Timestamp::GetCurrentTimestamp();
			}
			status.usable = true;
			return status;
		}
		if (stale_reason.empty()) {
			// rows were inserted: blocks whose states merge are read with them
			status.tails =
			    PlanTails(context, materialization, sources, watermark, changes, stamp.Stamped(), stale_reason);
		}
		if (stale_reason.empty()) {
			vector<string> tables;
			for (auto &tail : status.tails) {
				tables.push_back(tail.second.source.QualifiedName() + " since snapshot " + to_string(tail.second.from));
			}
			status.usable = true;
			status.reason = "reads the rows inserted into " + StringUtil::Join(tables, ", ");
			return status;
		}
	}
	if (model.definition->has_max_staleness) {
		auto age =
		    Timestamp::GetEpochSeconds(Timestamp::GetCurrentTimestamp()) - Timestamp::GetEpochSeconds(verified_at);
		if (age <= model.definition->max_staleness) {
			status.usable = true;
			status.reason = "within MAX_STALENESS (" + stale_reason + ")";
			return status;
		}
	}
	status.reason = stale_reason;
	return status;
}

} // namespace duckdb
