#include "semantic_materialization_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include "semantic_catalog_lookup.hpp"
#include "semantic_change_tracking.hpp"
#include "semantic_definition_exception.hpp"
#include "semantic_lowering.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Metadata: one row per materialization, in every database holding materialization tables
//===--------------------------------------------------------------------===//
string MetadataTable(const string &catalog) {
	return QuoteIdentifier(catalog) + "." + QuoteIdentifier(SEMANTIC_MATERIALIZATION_SCHEMA) + "." +
	       QuoteIdentifier(SEMANTIC_MATERIALIZATION_METADATA);
}

constexpr const char *METADATA_COLUMNS =
    "view_catalog VARCHAR, view_schema VARCHAR, view_name VARCHAR, name VARCHAR, definition BLOB, fingerprint VARCHAR, "
    "table_schema VARCHAR, tables VARCHAR[], watermark_catalogs VARCHAR[], watermark_snapshots UBIGINT[], "
    "verified_at TIMESTAMP, last_refresh VARCHAR, last_refresh_detail VARCHAR";
constexpr const char *METADATA_KEY =
    "view_catalog = $1 AND view_schema = $2 AND lower(view_name) = lower($3) AND lower(name) = lower($4)";

unique_ptr<QueryResult> RunStorageSQL(Connection &connection, const string &sql) {
	auto result = connection.Query(sql);
	if (result->HasError()) {
		result->ThrowError("semantic view materialization: ");
	}
	return result;
}

unique_ptr<QueryResult> RunPrepared(Connection &connection, const string &sql, vector<Value> values) {
	auto prepared = connection.Prepare(sql);
	if (prepared->HasError()) {
		throw BinderException("semantic view materialization: %s", prepared->GetError());
	}
	auto result = prepared->Execute(values);
	if (result->HasError()) {
		result->ThrowError("semantic view materialization: ");
	}
	return result;
}

Value StringList(const vector<string> &values) {
	vector<Value> list;
	for (auto &value : values) {
		list.emplace_back(value);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(list));
}

vector<Value> MetadataKey(const SemanticQualifiedName &view, const string &name) {
	return {Value(view.catalog), Value(view.schema), Value(view.name), Value(name)};
}

constexpr const char *STAMP_PREFIX = "semantic_layer materialization ";
constexpr const char *STAMP_WATERMARK = " at ";

//! `semantic_layer materialization <fingerprint> at "<catalog>"@<snapshot>, ...` (catalogs quoted as identifiers)
string StampComment(const string &fingerprint, const map<string, idx_t> &watermark) {
	vector<string> snapshots;
	for (auto &entry : watermark) {
		snapshots.push_back(KeywordHelper::WriteQuoted(entry.first, '"') + "@" + to_string(entry.second));
	}
	return STAMP_PREFIX + fingerprint + STAMP_WATERMARK + StringUtil::Join(snapshots, ", ");
}

//! Parses a comment written by StampComment; false for any other comment
bool ParseStamp(const string &comment, SemanticStoredStamp &stamp) {
	if (!StringUtil::StartsWith(comment, STAMP_PREFIX)) {
		return false;
	}
	idx_t pos = strlen(STAMP_PREFIX);
	auto end = comment.find(STAMP_WATERMARK, pos);
	if (end == string::npos || end == pos) {
		return false;
	}
	SemanticStoredStamp result;
	result.fingerprint = comment.substr(pos, end - pos);
	pos = end + strlen(STAMP_WATERMARK);
	while (pos < comment.size()) {
		if (!result.watermark.empty()) {
			if (comment.compare(pos, 2, ", ") != 0) {
				return false;
			}
			pos += 2;
		}
		if (pos >= comment.size() || comment[pos] != '"') {
			return false;
		}
		string catalog;
		for (pos++;; pos++) {
			if (pos >= comment.size()) {
				return false;
			}
			if (comment[pos] == '"') {
				if (pos + 1 < comment.size() && comment[pos + 1] == '"') {
					pos++;
				} else {
					break;
				}
			}
			catalog += comment[pos];
		}
		pos++;
		if (pos >= comment.size() || comment[pos] != '@') {
			return false;
		}
		auto digits = ++pos;
		while (pos < comment.size() && StringUtil::CharacterIsDigit(comment[pos])) {
			pos++;
		}
		if (pos == digits || pos - digits > 19) {
			return false;
		}
		result.watermark[catalog] = std::stoull(comment.substr(digits, pos - digits));
	}
	stamp = std::move(result);
	return true;
}

} // namespace

void StampMaterializationTables(Connection &connection, const SemanticMaterialization &materialization,
                                const map<string, idx_t> &watermark) {
	auto comment = SQLString::ToString(StampComment(materialization.fingerprint, watermark));
	for (idx_t b = 0; b < materialization.blocks.size(); b++) {
		RunStorageSQL(connection, "COMMENT ON TABLE " + materialization.TableName(b) + " IS " + comment);
	}
}

string ReadStoredStamp(ClientContext &context, const string &catalog, const string &schema,
                       const vector<string> &tables, SemanticStoredStamp &stamp) {
	stamp = SemanticStoredStamp();
	bool stamped = true;
	for (idx_t t = 0; t < tables.size(); t++) {
		auto entry = LookupCatalogEntry(context, CatalogType::TABLE_ENTRY, catalog, schema, tables[t]);
		if (!entry) {
			stamp = SemanticStoredStamp();
			return tables[t];
		}
		SemanticStoredStamp table_stamp;
		if (entry->comment.IsNull() || !ParseStamp(entry->comment.ToString(), table_stamp)) {
			// written before stamps were recorded
			stamped = false;
		} else if (t == 0) {
			stamp = std::move(table_stamp);
		} else if (table_stamp.fingerprint != stamp.fingerprint || table_stamp.watermark != stamp.watermark) {
			// the tables are stamped in one transaction: their comments were changed by hand
			stamped = false;
		}
	}
	if (!stamped) {
		stamp = SemanticStoredStamp();
	}
	return string();
}

//! The definition `model` gives a materialization, as recorded in its metadata row
static Value RecordedDefinition(const SemanticModel &model, const string &name) {
	ParsedSemanticMaterializationPayload payload;
	for (auto &parsed : model.definition->materializations) {
		if (StringUtil::CIEquals(parsed.name, name)) {
			payload.materialization = parsed.Copy();
		}
	}
	return SemanticLowering::Encode(payload);
}

//! Writes the whole metadata row of a materialization (in the transaction that built it)
void WriteMetadata(Connection &connection, const SemanticModel &model, const SemanticMaterialization &materialization,
                   const SemanticMaterializationState &state, const map<string, idx_t> &watermark,
                   timestamp_t verified_at, const string &outcome, const string &detail) {
	auto table = MetadataTable(state.catalog);
	RunStorageSQL(connection, "CREATE SCHEMA IF NOT EXISTS " + QuoteIdentifier(state.catalog) + "." +
	                              QuoteIdentifier(SEMANTIC_MATERIALIZATION_SCHEMA));
	RunStorageSQL(connection, "CREATE TABLE IF NOT EXISTS " + table + " (" + METADATA_COLUMNS + ")");
	RunPrepared(connection, "DELETE FROM " + table + " WHERE " + METADATA_KEY,
	            MetadataKey(state.owner, materialization.name));
	vector<Value> catalogs;
	vector<Value> snapshots;
	for (auto &entry : watermark) {
		catalogs.emplace_back(entry.first);
		snapshots.push_back(Value::UBIGINT(entry.second));
	}
	auto values = MetadataKey(state.owner, materialization.name);
	values.push_back(RecordedDefinition(model, materialization.name));
	values.emplace_back(materialization.fingerprint);
	values.emplace_back(state.schema);
	values.push_back(StringList(state.tables));
	values.push_back(Value::LIST(LogicalType::VARCHAR, std::move(catalogs)));
	values.push_back(Value::LIST(LogicalType::UBIGINT, std::move(snapshots)));
	values.push_back(Value::TIMESTAMP(verified_at));
	values.emplace_back(outcome);
	values.emplace_back(detail);
	RunPrepared(connection, "INSERT INTO " + table + " VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13)",
	            values);
	StampMaterializationTables(connection, materialization, watermark);
}

//! Updates the watermark and refresh outcome of a materialization's metadata row (after an incremental refresh)
void UpdateMetadata(Connection &connection, const SemanticMaterialization &materialization,
                    const SemanticMaterializationState &state, const map<string, idx_t> &watermark,
                    timestamp_t verified_at, const string &outcome, const string &detail) {
	vector<Value> catalogs;
	vector<Value> snapshots;
	for (auto &entry : watermark) {
		catalogs.emplace_back(entry.first);
		snapshots.push_back(Value::UBIGINT(entry.second));
	}
	auto values = MetadataKey(state.owner, materialization.name);
	values.push_back(Value::LIST(LogicalType::VARCHAR, std::move(catalogs)));
	values.push_back(Value::LIST(LogicalType::UBIGINT, std::move(snapshots)));
	values.push_back(Value::TIMESTAMP(verified_at));
	values.emplace_back(outcome);
	values.emplace_back(detail);
	RunPrepared(connection,
	            "UPDATE " + MetadataTable(state.catalog) +
	                " SET watermark_catalogs = $5, watermark_snapshots = $6, verified_at = $7, last_refresh = $8, "
	                "last_refresh_detail = $9 WHERE " +
	                METADATA_KEY,
	            values);
	StampMaterializationTables(connection, materialization, watermark);
}

void UpdateStoredDefinition(Connection &connection, const SemanticModel &model,
                            const SemanticMaterialization &materialization) {
	string catalog;
	SemanticQualifiedName owner;
	{
		lock_guard<mutex> guard(materialization.state->lock);
		if (materialization.state->tables.empty()) {
			// never stored
			return;
		}
		catalog = materialization.state->catalog;
		owner = materialization.state->owner;
	}
	if (!HasMetadata(*connection.context, catalog)) {
		return;
	}
	auto values = MetadataKey(owner, materialization.name);
	values.push_back(RecordedDefinition(model, materialization.name));
	RunPrepared(connection, "UPDATE " + MetadataTable(catalog) + " SET definition = $5 WHERE " + METADATA_KEY, values);
}

bool HasMetadata(ClientContext &context, const string &catalog_name) {
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(catalog_name));
	if (!catalog ||
	    !catalog->GetSchema(context, Identifier(SEMANTIC_MATERIALIZATION_SCHEMA), OnEntryNotFound::RETURN_NULL)) {
		return false;
	}
	return catalog->GetEntry(context, CatalogType::TABLE_ENTRY, Identifier(SEMANTIC_MATERIALIZATION_SCHEMA),
	                         Identifier(SEMANTIC_MATERIALIZATION_METADATA), OnEntryNotFound::RETURN_NULL) != nullptr;
}

//! Drops tables and deletes the metadata row of a materialization, in one transaction
static void DropStored(Connection &connection, const string &catalog, const vector<string> &tables,
                       const SemanticQualifiedName &view, const string &name) {
	for (auto &table : tables) {
		RunStorageSQL(connection, "DROP TABLE IF EXISTS " + table);
	}
	if (HasMetadata(*connection.context, catalog)) {
		RunPrepared(connection, "DELETE FROM " + MetadataTable(catalog) + " WHERE " + METADATA_KEY,
		            MetadataKey(view, name));
	}
}

void DropSemanticMaterializationTables(Connection &connection, const SemanticMaterialization &materialization) {
	auto &state = *materialization.state;
	vector<string> tables;
	string catalog;
	{
		lock_guard<mutex> guard(state.lock);
		if (!state.built && state.tables.empty()) {
			return;
		}
		for (idx_t b = 0; b < state.tables.size(); b++) {
			tables.push_back(materialization.TableName(b));
		}
		catalog = state.catalog;
	}
	DropStored(connection, catalog, tables, state.owner, materialization.name);
}

void DropStoredMaterialization(Connection &connection, const SemanticStoredMaterialization &stored) {
	vector<string> tables;
	for (auto &table : stored.tables) {
		tables.push_back(QuoteIdentifier(stored.catalog) + "." + QuoteIdentifier(stored.schema) + "." +
		                 QuoteIdentifier(table));
	}
	DropStored(connection, stored.catalog, tables, stored.view, stored.name);
}

void RenameStoredMaterializations(Connection &connection, const SemanticModel &model,
                                  const SemanticQualifiedName &previous_name, const string &storage_catalog) {
	for (auto &materialization : model.materializations) {
		if (!StringUtil::CIEquals(materialization->storage_catalog, storage_catalog)) {
			continue;
		}
		string catalog;
		{
			lock_guard<mutex> guard(materialization->state->lock);
			if (materialization->state->tables.empty()) {
				continue;
			}
			catalog = materialization->state->catalog;
		}
		if (!HasMetadata(*connection.context, catalog)) {
			continue;
		}
		auto values = MetadataKey(previous_name, materialization->name);
		values.emplace_back(model.Name().catalog);
		values.emplace_back(model.Name().schema);
		values.emplace_back(model.Name().name);
		RunPrepared(connection,
		            "UPDATE " + MetadataTable(catalog) +
		                " SET view_catalog = $5, view_schema = $6, view_name = $7 WHERE " + METADATA_KEY,
		            values);
	}
}

vector<SemanticMaterializationRecord> ReadStoredMaterializations(Connection &connection, const string &catalog,
                                                                 const SemanticQualifiedName &view) {
	vector<SemanticMaterializationRecord> records;
	if (!HasMetadata(*connection.context, catalog)) {
		return records;
	}
	auto result = RunPrepared(connection,
	                          "SELECT name, definition, fingerprint, table_schema, tables, "
	                          "watermark_catalogs, "
	                          "watermark_snapshots, verified_at, last_refresh, "
	                          "last_refresh_detail FROM " +
	                              MetadataTable(catalog) +
	                              " WHERE view_catalog = $1 AND view_schema = $2 AND "
	                              "lower(view_name) = lower($3)",
	                          {Value(view.catalog), Value(view.schema), Value(view.name)});
	auto rows = std::move(result);
	for (idx_t row = 0; row < rows->RowCount(); row++) {
		SemanticMaterializationRecord record;
		auto &entry = record.location;
		entry.catalog = catalog;
		entry.schema = rows->Collection().GetValue(3, row).ToString();
		entry.view = view;
		entry.name = rows->Collection().GetValue(0, row).ToString();
		auto tables = rows->Collection().GetValue(4, row);
		for (auto &table : ListValue::GetChildren(tables)) {
			entry.tables.push_back(table.ToString());
		}
		record.definition = std::move(
		    SemanticLowering::Decode<ParsedSemanticMaterializationPayload>(rows->Collection().GetValue(1, row))
		        ->materialization);
		record.fingerprint = rows->Collection().GetValue(2, row).ToString();
		auto catalogs = ListValue::GetChildren(rows->Collection().GetValue(5, row));
		auto snapshots = ListValue::GetChildren(rows->Collection().GetValue(6, row));
		if (catalogs.size() != snapshots.size()) {
			throw InvalidInputException("Invalid materialization metadata: watermark catalogs and snapshots "
			                            "have different lengths");
		}
		for (idx_t i = 0; i < catalogs.size(); i++) {
			record.watermark[catalogs[i].ToString()] = snapshots[i].GetValue<idx_t>();
		}
		record.verified_at = rows->Collection().GetValue(7, row).GetValue<timestamp_t>();
		record.last_refresh = rows->Collection().GetValue(8, row).ToString();
		record.last_refresh_detail = rows->Collection().GetValue(9, row).ToString();
		records.push_back(std::move(record));
	}
	if (!records.empty()) {
		// Older allocations used sanitized names, which could already have collided
		// before upgrading. Reject ambiguous ownership without deleting either
		// owner's recoverable data.
		auto conflicts = RunStorageSQL(connection, "SELECT lower(table_schema), lower(table_name) FROM (SELECT "
		                                           "table_schema, unnest(tables) AS table_name FROM " +
		                                               MetadataTable(catalog) + ") GROUP BY ALL HAVING count(*) > 1");
		set<pair<string, string>> ambiguous;
		for (idx_t row = 0; row < conflicts->RowCount(); row++) {
			ambiguous.emplace(conflicts->Collection().GetValue(0, row).ToString(),
			                  conflicts->Collection().GetValue(1, row).ToString());
		}
		for (auto &record : records) {
			for (auto &table : record.location.tables) {
				if (ambiguous.count({StringUtil::Lower(record.location.schema), StringUtil::Lower(table)})) {
					throw InvalidInputException("Invalid materialization metadata: "
					                            "multiple owners claim table %s.%s.%s",
					                            catalog, record.location.schema, table);
				}
			}
		}
	}
	return records;
}

bool ReattachStoredMaterialization(SemanticMaterialization &materialization,
                                   const SemanticMaterializationRecord &record) {
	auto &entry = record.location;
	auto &state = *materialization.state;
	state.owner = entry.view;
	state.catalog = entry.catalog;
	state.schema = entry.schema;
	state.tables = entry.tables;
	state.built =
	    record.fingerprint == materialization.fingerprint && entry.tables.size() == materialization.blocks.size();
	if (state.built) {
		state.watermark = record.watermark;
		state.stored_watermark = record.watermark;
		state.verified_at = record.verified_at;
		state.last_refresh = record.last_refresh;
		state.last_refresh_detail = record.last_refresh_detail;
	} else {
		state.last_refresh_detail = "its definition changed since it was built";
	}
	return state.built;
}

//! The databases that can store materializations of `model`: its own database (the default storage), the databases its
//! logical tables read, and those storing the materializations of `existing`. Searching a database opens a transaction
//! in it, which for a DuckLake catalog means loading its snapshot and schema from the metadata database: searching
//! every attached database made CREATE as slow as loading all of them.
static case_insensitive_set_t SearchedCatalogs(const SemanticModel &model, optional_ptr<const SemanticModel> existing) {
	case_insensitive_set_t result;
	result.insert(model.Name().catalog);
	for (auto &table : model.tables) {
		result.insert(table.read_catalogs.begin(), table.read_catalogs.end());
	}
	if (existing) {
		// a materialization of the replaced view that is not found again would be dropped as obsolete
		for (auto &materialization : existing->materializations) {
			result.insert(materialization->storage_catalog);
		}
	}
	return result;
}

vector<SemanticStoredMaterialization> RestoreSemanticMaterializations(ClientContext &context, SemanticModel &model,
                                                                      optional_ptr<const SemanticModel> existing) {
	vector<SemanticStoredMaterialization> obsolete;
	auto searched = SearchedCatalogs(model, existing);
	Connection connection(*context.db);
	connection.BeginTransaction();
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (database->IsSystem() || database->IsTemporary() ||
		    !searched.count(database->GetName().GetIdentifierName())) {
			continue;
		}
		auto &catalog = database->GetCatalog();
		if (!SemanticStoresMaterializations(catalog)) {
			continue;
		}
		for (auto &record :
		     ReadStoredMaterializations(connection, catalog.GetName().GetIdentifierName(), model.Name())) {
			auto &entry = record.location;
			bool defined = false;
			for (auto &materialization : model.materializations) {
				defined = defined || StringUtil::CIEquals(materialization->name, entry.name);
			}
			if (defined) {
				continue;
			}
			auto &parsed = record.definition;
			if (!parsed.storage_catalog.empty() || !StringUtil::CIEquals(entry.catalog, model.Name().catalog)) {
				parsed.storage_catalog = entry.catalog;
			}
			shared_ptr<SemanticMaterialization> materialization;
			try {
				materialization = PlanSemanticMaterialization(context, model, parsed);
			} catch (SemanticDefinitionException &) {
				obsolete.push_back(std::move(entry));
				continue;
			}
			if (!StringUtil::CIEquals(materialization->storage_catalog, entry.catalog) ||
			    !StringUtil::CIEquals(materialization->storage_schema, entry.schema)) {
				obsolete.push_back(std::move(entry));
				continue;
			}
			ReattachStoredMaterialization(*materialization, record);
			model.definition->materializations.push_back(parsed.Copy());
			model.materializations.push_back(std::move(materialization));
		}
	}
	connection.Commit();
	return obsolete;
}

} // namespace duckdb
