#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "semantic_analysis.hpp"
#include "semantic_model.hpp"
#include "semantic_materialization.hpp"
#include "semantic_query_compiler.hpp"
#include "semantic_time_spine.hpp"
#include "semantic_transforms.hpp"

namespace duckdb {

namespace {

//! A cycle of the directed graph (`next[node]`: the targets of node's edges), as the nodes along it with the first
//! node repeated at the end; empty when the graph is acyclic
vector<idx_t> FindCycle(const vector<vector<idx_t>> &next) {
	enum class Mark : uint8_t { UNVISITED, ON_PATH, DONE };
	vector<Mark> marks(next.size(), Mark::UNVISITED);
	vector<idx_t> path;
	vector<idx_t> cycle;
	std::function<bool(idx_t)> visit = [&](idx_t node) {
		marks[node] = Mark::ON_PATH;
		path.push_back(node);
		for (auto target : next[node]) {
			if (marks[target] == Mark::ON_PATH) {
				cycle.assign(std::find(path.begin(), path.end(), target), path.end());
				cycle.push_back(target);
				return true;
			}
			if (marks[target] == Mark::UNVISITED && visit(target)) {
				return true;
			}
		}
		path.pop_back();
		marks[node] = Mark::DONE;
		return false;
	};
	for (idx_t node = 0; node < next.size(); node++) {
		if (marks[node] == Mark::UNVISITED && visit(node)) {
			break;
		}
	}
	return cycle;
}

class SemanticModelBuilder {
public:
	SemanticModelBuilder(ClientContext &context, const ParsedSemanticView &parsed, const SemanticQualifiedName &name)
	    : context(context), model(NewModel(parsed, name)), definition(*model->definition) {
	}

	shared_ptr<SemanticModel> Build() {
		if (definition.dimensions.empty() && definition.metrics.empty()) {
			Fail("A semantic view must define at least one dimension or metric");
		}
		model->created_on = timestamp_tz_t(Timestamp::GetCurrentTimestamp());
		BuildTables();
		BuildRelationships();
		BuildGraph();
		BuildMembers();
		ResolveMemberKeys();
		ResolveMembers();
		ResolveOffsets();
		ResolveCumulatives();
		CheckMemberCycles();
		CheckCumulativeComposition();
		CheckMemberKinds();
		ProbeSemanticModelTypes(context, *model);
		PlanSemanticMaterializations(context, *model);
		return model;
	}

private:
	static shared_ptr<SemanticModel> NewModel(const ParsedSemanticView &parsed, const SemanticQualifiedName &name) {
		auto result = make_shared_ptr<SemanticModel>();
		result->definition = parsed.Copy();
		result->definition->name = name;
		return result;
	}

	template <typename... ARGS>
	[[noreturn]] void Fail(const string &message, ARGS... params) {
		throw BinderException("Invalid semantic view \"%s\": " + message, model->Name().name, params...);
	}

	//! The prefix of Fail's messages, for the checks shared with query-time transforms (semantic_transforms.hpp)
	string ErrorPrefix() const {
		return "Invalid semantic view \"" + model->Name().name + "\": ";
	}

	string ResolveColumn(const SemanticTable &table, const string &column, const string &what) {
		auto entry = table.columns.find(column);
		if (entry == table.columns.end()) {
			Fail("%s column \"%s\" does not exist in logical table \"%s\"", what, column, table.name);
		}
		return table.column_names[entry->second];
	}

	vector<string> ResolveColumns(const SemanticTable &table, const vector<string> &columns, const string &what) {
		vector<string> result;
		case_insensitive_set_t seen;
		for (auto &column : columns) {
			auto resolved = ResolveColumn(table, column, what);
			if (!seen.insert(resolved).second) {
				Fail("Duplicate %s column \"%s\" in logical table \"%s\"", what, resolved, table.name);
			}
			result.push_back(std::move(resolved));
		}
		return result;
	}

	static void CollectCatalogs(const LogicalOperator &op, case_insensitive_set_t &result) {
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto table = op.Cast<LogicalGet>().GetTable();
			if (table) {
				result.insert(table->ParentCatalog().GetName().GetIdentifierName());
			}
		}
		for (auto &child : op.children) {
			CollectCatalogs(*child, result);
		}
	}

	void BindColumns(SemanticTable &table) {
		auto node = make_uniq<SelectNode>();
		node->select_list.push_back(make_uniq<StarExpression>());
		node->from_table = table.source->Copy();
		SelectStatement statement;
		statement.node = std::move(node);
		auto binder = Binder::CreateBinder(context);
		auto bound = binder->Bind(statement.Cast<SQLStatement>());
		CollectCatalogs(*bound.plan, table.read_catalogs);
		table.column_names = IdentifiersToStrings(bound.names);
		table.column_types = bound.types;
		for (idx_t i = 0; i < table.column_names.size(); i++) {
			table.columns[table.column_names[i]] = i;
		}
	}

	void BuildTables() {
		for (auto &parsed : definition.tables) {
			SemanticTable table;
			if (parsed.source->type == TableReferenceType::BASE_TABLE) {
				auto &base = parsed.source->Cast<BaseTableRef>();
				// `x.table`: x may be a schema of the default database or a database (as in DuckDB's binder)
				auto name = base.GetQualifiedName();
				Binder::BindSchemaOrCatalog(context, name);
				auto &entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name));
				table.catalog_name = entry.ParentCatalog().GetName().GetIdentifierName();
				// a view's own database: binding it only reaches the tables it reads
				table.read_catalogs.insert(table.catalog_name);
				table.schema_name = entry.ParentSchema().name.GetIdentifierName();
				table.table_name = entry.name.GetIdentifierName();
				auto qualified = make_uniq<BaseTableRef>();
				qualified->SetQualifiedName(entry.ParentCatalog().GetName(), entry.ParentSchema().name, entry.name);
				table.source = std::move(qualified);
				table.name = parsed.alias.empty() ? base.Table().GetIdentifierName() : parsed.alias;
			} else {
				if (parsed.alias.empty()) {
					Fail("a logical table defined by a query needs an alias (<alias> AS (<query>))");
				}
				table.source = parsed.source->Copy();
				table.name = parsed.alias;
			}
			if (model->FindTable(table.name).IsValid()) {
				Fail("Duplicate logical table name \"%s\"", table.name);
			}
			BindColumns(table);
			table.primary_key = ResolveColumns(table, parsed.primary_key, "PRIMARY KEY");
			for (auto &unique : parsed.unique_keys) {
				table.unique_keys.push_back(ResolveColumns(table, unique, "UNIQUE"));
			}
			for (auto &range : parsed.range_constraints) {
				ParsedSemanticRangeConstraint constraint;
				constraint.name = range.name;
				constraint.start_column = ResolveColumn(table, range.start_column, "DISTINCT RANGE");
				constraint.end_column = ResolveColumn(table, range.end_column, "DISTINCT RANGE");
				if (StringUtil::CIEquals(constraint.start_column, constraint.end_column)) {
					Fail("DISTINCT RANGE on logical table \"%s\" needs two different columns", table.name);
				}
				table.range_constraints.push_back(std::move(constraint));
			}
			table.synonyms = parsed.synonyms;
			table.comment = parsed.comment;
			table.tags = parsed.tags;
			if (!parsed.time_column.empty()) {
				table.time_column = ResolveColumn(table, parsed.time_column, "TIME");
				auto &time_type = table.column_types[table.columns.at(table.time_column)];
				if (!SemanticIsTimeType(time_type)) {
					Fail("TIME column \"%s.%s\" must be a DATE or TIMESTAMP (%s)", table.name, table.time_column,
					     time_type.ToString());
				}
			}
			model->tables.push_back(std::move(table));
		}
		auto timed = std::any_of(model->tables.begin(), model->tables.end(),
		                         [](const SemanticTable &table) { return !table.time_column.empty(); });
		if (timed) {
			if (model->FindTable(SEMANTIC_TIME_SPINE_TABLE).IsValid()) {
				Fail("logical table name \"%s\" is reserved when a table declares TIME", SEMANTIC_TIME_SPINE_TABLE);
			}
			model->time_spine = model->tables.size();
			model->tables.push_back(SemanticTimeSpineTable());
		}
	}

	idx_t RequireTable(const string &name, const string &where) {
		auto table = model->FindTable(name);
		if (!table.IsValid()) {
			Fail("Unknown logical table \"%s\" in %s", name, where);
		}
		return table.GetIndex();
	}

	void BuildRelationships() {
		case_insensitive_set_t names;
		for (auto &parsed : definition.relationships) {
			SemanticRelationship rel;
			rel.from_table = RequireTable(parsed.from_table, "RELATIONSHIPS");
			rel.to_table = RequireTable(parsed.to_table, "RELATIONSHIPS");
			auto &from = model->tables[rel.from_table];
			auto &to = model->tables[rel.to_table];
			rel.name = parsed.name;
			if (rel.name.empty()) {
				rel.name = from.name + "_to_" + to.name;
				auto base_name = rel.name;
				for (idx_t n = 2; names.count(rel.name); n++) {
					rel.name = base_name + "_" + to_string(n);
				}
			}
			if (names.count(rel.name)) {
				Fail("Duplicate relationship name \"%s\"", rel.name);
			}
			names.insert(rel.name);
			if (rel.from_table == rel.to_table) {
				Fail("Relationship \"%s\": logical table \"%s\" cannot reference itself", rel.name, from.name);
			}
			ResolveReferencingKey(from, parsed, rel);
			if (parsed.is_range) {
				ResolveRangeReference(parsed, rel);
			} else {
				ResolveKeyReference(parsed, rel);
			}
			if (!rel.IsEquiJoin() || model->IsTimeSpine(rel.to_table)) {
				// ASOF, range and TIME relationships are keyed by columns
				ResolveColumns(from, rel.from_columns, "Relationship");
			}
			if (model->IsTimeSpine(rel.to_table)) {
				CheckTimeSpineReference(rel);
			}
			// never walk from the time spine back to a table, even when the referencing column is a key (a name that
			// is not a column, keying the relationship by a member, is never one)
			rel.one_to_one = rel.IsEquiJoin() && !model->IsTimeSpine(rel.to_table) && from.IsKey(rel.from_columns);
			model->relationships.push_back(std::move(rel));
		}
		AddTimeRelationships(names);
	}

	//! The referencing columns of a relationship. A name that is not a column of the table names one of its dimensions
	//! or facts, resolved once the members are known (ResolveMemberKeys)
	void ResolveReferencingKey(const SemanticTable &from, const ParsedSemanticRelationship &parsed,
	                           SemanticRelationship &rel) {
		case_insensitive_set_t seen;
		for (auto &column : parsed.from_columns) {
			auto entry = from.columns.find(column);
			auto resolved = entry == from.columns.end() ? column : from.column_names[entry->second];
			if (!seen.insert(resolved).second) {
				Fail("Duplicate Relationship column \"%s\" in logical table \"%s\"", resolved, from.name);
			}
			rel.from_columns.push_back(resolved);
		}
		rel.from_members.assign(rel.from_columns.size(), DConstants::INVALID_INDEX);
		rel.from_values.resize(rel.from_columns.size());
	}

	//! The members naming the referencing keys that are not columns
	void ResolveMemberKeys() {
		for (auto &rel : model->relationships) {
			auto &from = model->tables[rel.from_table];
			for (idx_t c = 0; c < rel.from_columns.size(); c++) {
				auto &name = rel.from_columns[c];
				if (from.columns.count(name)) {
					continue;
				}
				auto member = model->FindMember(rel.from_table, name);
				if (!member.IsValid() || !model->members[member.GetIndex()].IsRowLevel()) {
					Fail("Relationship column \"%s\" does not exist in logical table \"%s\"", name, from.name);
				}
				rel.from_members[c] = member.GetIndex();
				name = model->members[member.GetIndex()].Name();
			}
		}
	}

	//! The values of the member keys (SemanticRelationship::from_values): computable before the join, which they do
	//! not need themselves (directly or through the keys of the joins they need)
	void ResolveMemberKeyValues(SemanticAnalyzer &analyzer) {
		// per relationship, those on the paths its member keys read through
		vector<vector<idx_t>> needs(model->relationships.size());
		for (idx_t r = 0; r < model->relationships.size(); r++) {
			auto &rel = model->relationships[r];
			for (idx_t c = 0; c < rel.from_columns.size(); c++) {
				auto m = rel.from_members[c];
				if (m == DConstants::INVALID_INDEX) {
					continue;
				}
				auto &member = model->members[m];
				auto what = "Relationship \"" + rel.name + "\" keyed by " + What(m);
				rel.from_values[c] = MemberKeyValue(analyzer, *member.resolved, what);
				set<idx_t> tables;
				analyzer.RowTables(*member.resolved, member.table, tables, what);
				for (auto table : tables) {
					if (model->IsTimeSpine(table)) {
						Fail("%s: the dimension cannot read the time spine", what);
					}
					for (auto &edge : model->Path(member.table, table)) {
						needs[r].push_back(edge.relationship);
					}
				}
			}
		}
		auto cycle = FindCycle(needs);
		if (!cycle.empty()) {
			Fail("Relationship \"%s\" is keyed by a dimension that reads through the relationship itself",
			     model->relationships[cycle[0]].name);
		}
	}

	//! A row-level member key's value with its members expanded: columns only, without aggregates, window functions
	//! or subqueries
	unique_ptr<ParsedExpression> MemberKeyValue(SemanticAnalyzer &analyzer, const ParsedExpression &expr,
	                                            const string &what) {
		if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY ||
		    expr.GetExpressionClass() == ExpressionClass::WINDOW || analyzer.IsAggregate(expr)) {
			Fail("%s: the dimension must be a row-level expression without aggregates, window functions or subqueries",
			     what);
		}
		auto ref = SemanticMarkers::Classify(expr);
		if (ref.Is(SemanticRefKind::MEMBER)) {
			auto &member = model->members[ref.index];
			if (!member.IsRowLevel()) {
				Fail("%s: the dimension cannot read a metric", what);
			}
			auto result = MemberKeyValue(analyzer, *member.resolved, what);
			result->SetAlias(expr.GetAlias());
			return result;
		}
		auto result = expr.Copy();
		ParsedExpressionIterator::EnumerateChildren(
		    *result, [&](unique_ptr<ParsedExpression> &child) { child = MemberKeyValue(analyzer, *child, what); });
		return result;
	}

	//! A relationship into the time spine references its day from one DATE or timestamp column
	void CheckTimeSpineReference(const SemanticRelationship &rel) {
		if (rel.is_range || rel.asof_index != DConstants::INVALID_INDEX || rel.from_columns.size() != 1 ||
		    !StringUtil::CIEquals(rel.to_columns[0], SEMANTIC_TIME_SPINE_COLUMN)) {
			Fail("relationship \"%s\": a relationship to \"%s\" references its \"%s\" column from exactly one column",
			     rel.name, SEMANTIC_TIME_SPINE_TABLE, SEMANTIC_TIME_SPINE_COLUMN);
		}
		auto &from = model->tables[rel.from_table];
		auto &time_type = from.column_types[from.columns.at(rel.from_columns[0])];
		if (!SemanticIsTimeType(time_type)) {
			Fail("relationship \"%s\": column \"%s.%s\" must be a DATE or TIMESTAMP to reference \"%s\" (%s)", rel.name,
			     from.name, rel.from_columns[0], SEMANTIC_TIME_SPINE_TABLE, time_type.ToString());
		}
	}

	//! TIME (<column>): the table's default relationship into the time spine
	void AddTimeRelationships(case_insensitive_set_t &names) {
		for (idx_t t = 0; t < model->tables.size(); t++) {
			auto &table = model->tables[t];
			if (table.time_column.empty()) {
				continue;
			}
			SemanticRelationship rel;
			rel.name = table.name + "_to_" + SEMANTIC_TIME_SPINE_TABLE;
			rel.from_table = t;
			rel.to_table = model->time_spine.GetIndex();
			rel.from_columns = {table.time_column};
			rel.from_members = {DConstants::INVALID_INDEX};
			rel.from_values.resize(1);
			rel.to_columns = {SEMANTIC_TIME_SPINE_COLUMN};
			rel.is_default = true;
			if (!names.insert(rel.name).second) {
				Fail("relationship name \"%s\" is generated for TIME (%s) of logical table \"%s\"; rename the other "
				     "relationship",
				     rel.name, table.time_column, table.name);
			}
			model->relationships.push_back(std::move(rel));
		}
	}

	//! REFERENCES t (BETWEEN start AND end EXCLUSIVE): needs a matching DISTINCT RANGE constraint on t
	void ResolveRangeReference(const ParsedSemanticRelationship &parsed, SemanticRelationship &rel) {
		auto &to = model->tables[rel.to_table];
		rel.is_range = true;
		rel.range_start = ResolveColumn(to, parsed.range_start, "Relationship");
		rel.range_end = ResolveColumn(to, parsed.range_end, "Relationship");
		if (rel.from_columns.size() != 1) {
			Fail("Relationship \"%s\": a range relationship takes exactly one column", rel.name);
		}
		for (auto &range : to.range_constraints) {
			if (StringUtil::CIEquals(range.start_column, rel.range_start) &&
			    StringUtil::CIEquals(range.end_column, rel.range_end)) {
				return;
			}
		}
		Fail("Relationship \"%s\": logical table \"%s\" needs a CONSTRAINT ... DISTINCT RANGE BETWEEN %s AND %s "
		     "EXCLUSIVE",
		     rel.name, to.name, rel.range_start, rel.range_end);
	}

	//! REFERENCES t [(columns)]: the referenced columns default to t's key and must be a key unless ASOF
	void ResolveKeyReference(const ParsedSemanticRelationship &parsed, SemanticRelationship &rel) {
		auto &from = model->tables[rel.from_table];
		auto &to = model->tables[rel.to_table];
		if (parsed.to_columns.empty()) {
			if (!to.primary_key.empty()) {
				rel.to_columns = to.primary_key;
			} else if (to.unique_keys.size() == 1) {
				rel.to_columns = to.unique_keys[0];
			} else {
				Fail("Relationship \"%s\": logical table \"%s\" has no PRIMARY KEY or single UNIQUE key; specify the "
				     "referenced columns",
				     rel.name, to.name);
			}
		} else {
			rel.to_columns = ResolveColumns(to, parsed.to_columns, "Relationship");
			rel.asof_index = parsed.asof_index;
			if (rel.asof_index == DConstants::INVALID_INDEX && !to.IsKey(rel.to_columns)) {
				Fail("Relationship \"%s\": referenced columns (%s) of logical table \"%s\" must be the PRIMARY KEY or "
				     "a UNIQUE key",
				     rel.name, StringUtil::Join(rel.to_columns, ", "), to.name);
			}
		}
		if (rel.from_columns.size() != rel.to_columns.size()) {
			Fail("Relationship \"%s\": column count mismatch between %s (%d) and %s (%d)", rel.name, from.name,
			     rel.from_columns.size(), to.name, rel.to_columns.size());
		}
	}

	void BuildGraph() {
		auto table_count = model->tables.size();
		model->edges.resize(table_count);
		vector<vector<idx_t>> declared(table_count);
		for (idx_t r = 0; r < model->relationships.size(); r++) {
			auto &rel = model->relationships[r];
			model->edges[rel.from_table].push_back(SemanticEdge {r, false, rel.to_table});
			declared[rel.from_table].push_back(rel.to_table);
			if (rel.one_to_one) {
				model->edges[rel.to_table].push_back(SemanticEdge {r, true, rel.from_table});
			}
		}
		// no circular relationships (declared direction)
		auto cycle = FindCycle(declared);
		if (!cycle.empty()) {
			vector<string> names;
			for (auto table : cycle) {
				names.push_back(model->tables[table].name);
			}
			Fail("Relationships form a circular path: %s", StringUtil::Join(names, " -> "));
		}
		// count simple paths (capped at 2)
		model->path_count.assign(table_count, vector<idx_t>(table_count, 0));
		for (idx_t source = 0; source < table_count; source++) {
			auto &counts = model->path_count[source];
			vector<bool> visited(table_count, false);
			idx_t steps = 0;
			std::function<void(idx_t)> walk = [&](idx_t node) {
				if (++steps > 100000) {
					Fail("relationship graph is too complex");
				}
				counts[node] = MinValue<idx_t>(counts[node] + 1, 2);
				visited[node] = true;
				for (auto &edge : model->edges[node]) {
					if (!visited[edge.target]) {
						walk(edge.target);
					}
				}
				visited[node] = false;
			};
			walk(source);
			counts[source] = 1;
		}
	}

	void AddMembers(const vector<ParsedSemanticMember> &parsed_members) {
		for (auto &parsed : parsed_members) {
			AddMember(parsed);
		}
	}

	void AddMember(const ParsedSemanticMember &parsed) {
		SemanticMember member;
		member.parsed = &parsed;
		if (parsed.table.empty()) {
			member.table = DConstants::INVALID_INDEX;
			for (auto &existing : model->members) {
				if (existing.Kind() == SemanticMemberKind::METRIC &&
				    StringUtil::CIEquals(existing.Name(), member.Name())) {
					Fail("Derived metric \"%s\" has the same name as another metric", member.Name());
				}
			}
		} else {
			member.table = RequireTable(parsed.table, "\"" + parsed.FullName() + "\"");
			if (model->IsTimeSpine(member.table) && parsed.kind != SemanticMemberKind::DIMENSION) {
				Fail("logical table \"%s\" is the time spine; only dimensions can be defined on it",
				     SEMANTIC_TIME_SPINE_TABLE);
			}
		}
		for (auto &existing : model->members) {
			if (existing.table == member.table && StringUtil::CIEquals(existing.Name(), member.Name())) {
				Fail("Duplicate semantic expression \"%s\"", parsed.FullName());
			}
			if (existing.IsDerived() && member.Kind() == SemanticMemberKind::METRIC &&
			    StringUtil::CIEquals(existing.Name(), member.Name())) {
				Fail("Metric \"%s\" has the same name as a derived metric", parsed.FullName());
			}
		}
		for (auto &rel_name : parsed.using_relationships) {
			if (member.Kind() != SemanticMemberKind::METRIC) {
				Fail("USING is only allowed on metrics (\"%s\")", parsed.FullName());
			}
			idx_t found = DConstants::INVALID_INDEX;
			for (idx_t r = 0; r < model->relationships.size(); r++) {
				if (StringUtil::CIEquals(model->relationships[r].name, rel_name)) {
					found = r;
				}
			}
			if (found == DConstants::INVALID_INDEX) {
				Fail("Unknown relationship \"%s\" in USING of \"%s\"", rel_name, parsed.FullName());
			}
			member.using_relationships.push_back(found);
		}
		if (!parsed.non_additive_by.empty() && member.Kind() != SemanticMemberKind::METRIC) {
			Fail("NON ADDITIVE BY is only allowed on metrics (\"%s\")", parsed.FullName());
		}
		if (parsed.filter && member.Kind() != SemanticMemberKind::METRIC) {
			Fail("FILTER is only allowed on metrics (\"%s\")", parsed.FullName());
		}
		if (!parsed.offset_dimension.empty() && member.Kind() != SemanticMemberKind::METRIC) {
			Fail("OFFSET is only allowed on metrics (\"%s\")", parsed.FullName());
		}
		if (!parsed.cumulative_dimension.empty() && member.Kind() != SemanticMemberKind::METRIC) {
			Fail("CUMULATIVE is only allowed on metrics (\"%s\")", parsed.FullName());
		}
		model->members.push_back(std::move(member));
	}

	void BuildMembers() {
		AddMembers(definition.facts);
		AddMembers(definition.dimensions);
		AddMembers(definition.metrics);
		if (model->time_spine.IsValid()) {
			model->generated_members = SemanticTimeSpineDimensions();
			for (auto &dimension : model->generated_members) {
				AddMember(*dimension);
			}
		}
	}

	string What(idx_t member_idx) {
		auto &member = model->members[member_idx];
		auto kind = SemanticModel::KindDisplayName(member.Kind());
		if (member.IsDerived()) {
			kind = "Derived metric";
		}
		return kind + " \"" + model->MemberDisplayName(member_idx) + "\"";
	}

	void ResolveMembers() {
		for (idx_t m = 0; m < model->members.size(); m++) {
			auto &member = model->members[m];
			SemanticResolveContext resolve_context;
			resolve_context.owner_table = member.table;
			resolve_context.self_member = m;
			resolve_context.what = What(m);
			member.resolved = model->Resolve(member.Expression(), resolve_context);
			for (auto &order : member.parsed->non_additive_by) {
				SemanticNonAdditive entry;
				resolve_context.self_member = DConstants::INVALID_INDEX;
				entry.resolved = model->Resolve(*order.expression, resolve_context);
				entry.type = order.type == OrderType::DESCENDING ? OrderType::DESCENDING : OrderType::ASCENDING;
				entry.null_order = order.null_order;
				if (entry.null_order == OrderByNullType::ORDER_DEFAULT) {
					// Snowflake defaults: ASC NULLS LAST, DESC NULLS FIRST
					entry.null_order =
					    entry.type == OrderType::ASCENDING ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST;
				}
				member.non_additive.push_back(std::move(entry));
			}
			if (member.parsed->filter) {
				resolve_context.self_member = DConstants::INVALID_INDEX;
				resolve_context.what = What(m) + " FILTER";
				member.filter = model->Resolve(*member.parsed->filter, resolve_context);
			}
		}
	}

	//! The dimension of a metric's OFFSET / CUMULATIVE clause: a dimension defined as a column (returned), or, when
	//! `allow_grain`, a time spine grain (whose returned ref is not a COLUMN)
	SemanticRef ResolveColumnDimension(const vector<string> &name_parts, idx_t m, const string &what, idx_t &dimension,
	                                   bool allow_grain = false) {
		auto name = StringUtil::Join(name_parts, ".");
		SemanticResolveContext resolve_context;
		resolve_context.owner_table = model->members[m].table;
		resolve_context.what = what;
		string error;
		auto ref = model->Lookup(name_parts, resolve_context, error);
		if (ref.Is(SemanticRefKind::NONE)) {
			Fail("%s: %s", what, error.empty() ? "unknown dimension \"" + name + "\"" : error);
		}
		if (!ref.Is(SemanticRefKind::MEMBER) || model->members[ref.index].Kind() != SemanticMemberKind::DIMENSION) {
			Fail("%s: \"%s\" is not a dimension", what, name);
		}
		auto column = SemanticMarkers::Classify(*model->members[ref.index].resolved);
		if (!column.Is(SemanticRefKind::COLUMN) && !(allow_grain && SemanticIsTimeSpineGrain(*model, ref.index))) {
			Fail("%s: dimension \"%s\" must be defined as a column of its logical table", what, name);
		}
		dimension = ref.index;
		return column;
	}

	//! OFFSET dimensions resolve to a dimension defined as a column; the interval must be constant and shift the
	//! column's type (SemanticMakeOffset). Equal offsets are stored once.
	void ResolveOffsets() {
		SemanticAnalyzer analyzer(*model, context);
		for (idx_t m = 0; m < model->members.size(); m++) {
			auto &member = model->members[m];
			auto &parsed = *member.parsed;
			if (parsed.offset_dimension.empty()) {
				continue;
			}
			auto what = What(m) + " OFFSET";
			idx_t dimension;
			ResolveColumnDimension(parsed.offset_dimension, m, what, dimension);
			auto offset = SemanticMakeOffset(analyzer, dimension, *parsed.offset_interval, ErrorPrefix() + what);
			auto existing = std::find_if(model->offsets.begin(), model->offsets.end(),
			                             [&](const SemanticOffset &other) { return other.Equals(offset); });
			if (existing == model->offsets.end()) {
				model->offsets.push_back(std::move(offset));
				existing = model->offsets.end() - 1;
			}
			member.offset = NumericCast<idx_t>(existing - model->offsets.begin());
		}
	}

	//! CUMULATIVE dimensions resolve like OFFSET dimensions; the OVER window is constant and the window condition
	//! binds over the column's type (SemanticMakeCumulative). Equal clauses are stored once.
	void ResolveCumulatives() {
		SemanticAnalyzer analyzer(*model, context);
		for (idx_t m = 0; m < model->members.size(); m++) {
			auto &member = model->members[m];
			auto &parsed = *member.parsed;
			if (parsed.cumulative_dimension.empty()) {
				continue;
			}
			auto what = What(m) + " CUMULATIVE";
			idx_t dimension;
			ResolveColumnDimension(parsed.cumulative_dimension, m, what, dimension, true);
			auto cumulative =
			    SemanticMakeCumulative(analyzer, dimension, parsed.cumulative_window.get(), parsed.cumulative_part,
			                           parsed.cumulative_period, ErrorPrefix() + what);
			auto existing = std::find_if(model->cumulatives.begin(), model->cumulatives.end(),
			                             [&](const SemanticCumulative &other) { return other.Equals(cumulative); });
			if (existing == model->cumulatives.end()) {
				model->cumulatives.push_back(std::move(cumulative));
				existing = model->cumulatives.end() - 1;
			}
			member.cumulative = NumericCast<idx_t>(existing - model->cumulatives.begin());
		}
	}

	static void CollectMemberRefs(const ParsedExpression &expr, vector<idx_t> &out) {
		auto ref = SemanticMarkers::Classify(expr);
		if (ref.Is(SemanticRefKind::MEMBER)) {
			out.push_back(ref.index);
			return;
		}
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { CollectMemberRefs(child, out); });
	}

	void CheckMemberCycles() {
		auto count = model->members.size();
		vector<vector<idx_t>> deps(count);
		for (idx_t m = 0; m < count; m++) {
			CollectMemberRefs(*model->members[m].resolved, deps[m]);
			if (model->members[m].filter) {
				CollectMemberRefs(*model->members[m].filter, deps[m]);
			}
		}
		auto cycle = FindCycle(deps);
		if (!cycle.empty()) {
			vector<string> names;
			for (auto member : cycle) {
				names.push_back(model->MemberDisplayName(member));
			}
			Fail("Circular reference between semantic expressions: %s", StringUtil::Join(names, " -> "));
		}
	}

	//! The metrics `metric` builds on: those its expression references, directly or through other metrics
	vector<idx_t> MetricsBelow(idx_t metric) {
		vector<idx_t> result;
		vector<idx_t> pending {metric};
		while (!pending.empty()) {
			vector<idx_t> references;
			CollectMemberRefs(*model->members[pending.back()].resolved, references);
			pending.pop_back();
			for (auto reference : references) {
				if (model->members[reference].Kind() == SemanticMemberKind::METRIC &&
				    std::find(result.begin(), result.end(), reference) == result.end()) {
					result.push_back(reference);
					pending.push_back(reference);
				}
			}
		}
		return result;
	}

	//! CUMULATIVE metrics build on plain metrics only (no OFFSET, CUMULATIVE or NON ADDITIVE BY below them), and
	//! semi-additive ones on no CUMULATIVE metric
	void CheckCumulativeComposition() {
		for (idx_t m = 0; m < model->members.size(); m++) {
			auto &member = model->members[m];
			auto cumulative = member.cumulative.IsValid();
			auto semi_additive = !member.non_additive.empty();
			if (cumulative && semi_additive) {
				Fail("%s cannot combine CUMULATIVE and NON ADDITIVE BY", What(m));
			}
			if (!cumulative && !semi_additive) {
				continue;
			}
			for (auto below : MetricsBelow(m)) {
				auto &other = model->members[below];
				if (cumulative) {
					auto clause = other.TimeClause();
					if (clause) {
						Fail("%s uses CUMULATIVE and cannot reference metric \"%s\", which uses %s", What(m),
						     model->MemberDisplayName(below), clause);
					}
				} else if (other.cumulative.IsValid()) {
					Fail("%s is semi-additive and cannot reference metric \"%s\", which uses CUMULATIVE", What(m),
					     model->MemberDisplayName(below));
				}
			}
		}
	}

	//! Child aggregations in a row-level expression on `table` must aggregate rows of finer tables
	void CheckChildAggregations(SemanticAnalyzer &analyzer, const ParsedExpression &expr, idx_t table,
	                            const string &what) {
		if (analyzer.IsAggregate(expr)) {
			auto home = analyzer.AggregateHome(expr.Cast<FunctionExpression>(), table, what);
			if (home == table || !model->Reaches(home, table) || model->Reaches(table, home)) {
				Fail("%s cannot contain an aggregate over rows of logical table \"%s\"; only rows of tables with "
				     "a higher granularity (that reference \"%s\") can be aggregated",
				     what, model->tables[home].name, model->tables[table].name);
			}
			return;
		}
		auto ref = SemanticMarkers::Classify(expr);
		if (ref.Is(SemanticRefKind::MEMBER)) {
			auto member = ref.index;
			if (model->members[member].Kind() == SemanticMemberKind::METRIC) {
				vector<SemanticAtom> atoms;
				analyzer.DecomposeMetric(member, atoms, what);
				for (auto &atom : atoms) {
					if (!atom.context.offsets.empty()) {
						Fail("%s cannot reference metric \"%s\", which uses OFFSET", what,
						     model->MemberDisplayName(member));
					}
					if (atom.context.cumulative != DConstants::INVALID_INDEX) {
						Fail("%s cannot reference metric \"%s\", which uses CUMULATIVE", what,
						     model->MemberDisplayName(member));
					}
					if (atom.home == table || !model->Reaches(atom.home, table) || model->Reaches(table, atom.home)) {
						Fail("%s cannot reference metric \"%s\": its logical table must have a higher granularity "
						     "than \"%s\"",
						     what, model->MemberDisplayName(member), model->tables[table].name);
					}
				}
			}
			return;
		}
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { CheckChildAggregations(analyzer, child, table, what); });
	}

	void CheckMemberKinds() {
		// first, as the checks of a member also analyze the metrics it references
		for (idx_t m = 0; m < model->members.size(); m++) {
			CheckNoQueryForms(m, What(m));
		}
		SemanticAnalyzer analyzer(*model, context);
		for (idx_t m = 0; m < model->members.size(); m++) {
			auto what = What(m);
			CheckNoWindowMetricReferences(m, what);
			if (model->members[m].IsRowLevel()) {
				CheckRowLevelMember(analyzer, m, what);
			} else {
				CheckMetric(analyzer, m, what);
			}
		}
		ResolveMemberKeyValues(analyzer);
	}

	//! time_shift() / cumulative() are query-time forms of OFFSET / CUMULATIVE, and AGG(<metric>) [FILTER (WHERE ...)]
	//! the query-time form of a metric reference [with FILTER]
	void CheckNoQueryForms(idx_t member, const string &what) {
		auto &resolved = *model->members[member].resolved;
		auto call = SemanticFindTransformCall(resolved);
		if (call) {
			auto &name = call->FunctionName().GetIdentifierName();
			Fail("%s: %s() is only allowed in queries; use %s (...) in a definition", what, name,
			     StringUtil::CIEquals(name, "time_shift") ? "OFFSET" : "CUMULATIVE");
		}
		if (SemanticContainsAggCall(resolved)) {
			Fail("%s: AGG() is only allowed in queries; reference metrics by name in a definition, and filter them "
			     "with the metric FILTER (WHERE ...) clause",
			     what);
		}
	}

	//! Window-function metrics cannot be used by other semantic expressions
	void CheckNoWindowMetricReferences(idx_t member, const string &what) {
		vector<idx_t> references;
		CollectMemberRefs(*model->members[member].resolved, references);
		for (auto reference : references) {
			auto &target = model->members[reference];
			if (target.Kind() == SemanticMemberKind::METRIC && SemanticAnalyzer::ContainsWindow(*target.resolved)) {
				Fail("%s cannot reference window function metric \"%s\"", what, model->MemberDisplayName(reference));
			}
		}
	}

	//! Facts and dimensions read their own table and the tables it references
	void CheckRowLevelMember(SemanticAnalyzer &analyzer, idx_t m, const string &what) {
		auto &member = model->members[m];
		CheckChildAggregations(analyzer, *member.resolved, member.table, what);
		member.aggregates = analyzer.ContainsAggregateOrMetric(*member.resolved);
		set<idx_t> tables;
		analyzer.RowTables(*member.resolved, member.table, tables, what);
		for (auto table : tables) {
			if (!model->Reaches(member.table, table)) {
				Fail("%s references logical table \"%s\", which is not reachable from \"%s\" through many-to-one "
				     "relationships",
				     what, model->tables[table].name, model->tables[member.table].name);
			}
			vector<SemanticEdge> path;
			if (model->IsTimeSpine(table) && !model->IsTimeSpine(member.table) &&
			    model->TryPath(member.table, table, {}, path) != SemanticPathResult::FOUND) {
				Fail("%s reads \"%s\", which logical table \"%s\" reaches through several TIME columns", what,
				     model->tables[table].name, model->tables[member.table].name);
			}
		}
	}

	void CheckMetric(SemanticAnalyzer &analyzer, idx_t m, const string &what) {
		auto &member = model->members[m];
		if (member.cumulative.IsValid() && SemanticAnalyzer::ContainsWindow(*member.resolved)) {
			Fail("%s: CUMULATIVE metrics cannot use window functions", what);
		}
		if (member.filter && !SemanticIsRowLevelCondition(analyzer, *member.filter)) {
			Fail("%s: %s", what, SEMANTIC_ROW_LEVEL_FILTER_ERROR);
		}
		if (SemanticAnalyzer::ContainsWindow(*member.resolved)) {
			set<idx_t> dimensions;
			analyzer.WindowDimensions(*member.resolved, dimensions);
			for (auto dimension : dimensions) {
				if (!member.IsDerived() && !model->Reaches(member.table, model->members[dimension].table)) {
					Fail("%s: window dimension \"%s\" is not accessible from logical table \"%s\"", what,
					     model->MemberDisplayName(dimension), model->tables[member.table].name);
				}
			}
		}
		if (!analyzer.ContainsAggregateOrMetric(*member.resolved)) {
			Fail("%s must use an aggregate function", what);
		}
		for (auto &entry : member.non_additive) {
			set<idx_t> tables;
			analyzer.RowTables(*entry.resolved, DConstants::INVALID_INDEX, tables, what + " NON ADDITIVE BY");
			for (auto table : tables) {
				if (member.IsDerived() || !model->Reaches(member.table, table)) {
					Fail("%s: NON ADDITIVE BY dimensions must belong to its logical table or tables it references",
					     what);
				}
			}
		}
		vector<SemanticAtom> atoms;
		auto post = analyzer.DecomposeMetric(m, atoms, what);
		// AVERAGE averages each aggregate: only a metric that is a single aggregate has its value averaged
		if (member.cumulative.IsValid() &&
		    model->cumulatives[member.cumulative.GetIndex()].period == SemanticCumulativePeriod::AVERAGE &&
		    (atoms.size() != 1 || !SemanticMarkers::Classify(*post).Is(SemanticRefKind::ATOM))) {
			Fail("%s: CUMULATIVE ... AVERAGE requires a metric computed from a single aggregate (averaging each "
			     "aggregate of an expression would not average its value)",
			     what);
		}
		if (member.IsDerived()) {
			return;
		}
		for (auto &atom : atoms) {
			if (!model->Reaches(atom.home, member.table) && !model->Reaches(member.table, atom.home)) {
				Fail("%s aggregates rows of logical table \"%s\", which is not related to \"%s\"", what,
				     model->tables[atom.home].name, model->tables[member.table].name);
			}
		}
	}

private:
	ClientContext &context;
	shared_ptr<SemanticModel> model;
	//! The model's own copy of the definition (members point into it)
	ParsedSemanticView &definition;
};

} // namespace

shared_ptr<SemanticModel> BuildSemanticModel(ClientContext &context, const ParsedSemanticView &definition,
                                             const SemanticQualifiedName &resolved_name) {
	SemanticModelBuilder builder(context, definition, resolved_name);
	return builder.Build();
}

} // namespace duckdb
