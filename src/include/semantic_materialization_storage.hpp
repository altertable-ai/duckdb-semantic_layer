#pragma once

#include "semantic_materialization_internal.hpp"

namespace duckdb {

//! The persisted row, decoded once at the storage boundary.
struct SemanticMaterializationRecord {
	SemanticStoredMaterialization location;
	ParsedSemanticMaterialization definition;
	string fingerprint;
	map<string, idx_t> watermark;
	timestamp_t verified_at;
	string last_refresh;
	string last_refresh_detail;

	SemanticMaterializationRecord() = default;
	SemanticMaterializationRecord(const SemanticMaterializationRecord &) = delete;
	SemanticMaterializationRecord &operator=(const SemanticMaterializationRecord &) = delete;
	SemanticMaterializationRecord(SemanticMaterializationRecord &&) noexcept = default;
	SemanticMaterializationRecord &operator=(SemanticMaterializationRecord &&) noexcept = default;
};

bool HasMetadata(ClientContext &context, const string &catalog);
vector<SemanticMaterializationRecord> ReadStoredMaterializations(Connection &connection, const string &catalog,
                                                                 const SemanticQualifiedName &view);
bool ReattachStoredMaterialization(SemanticMaterialization &materialization,
                                   const SemanticMaterializationRecord &record);
void WriteMetadata(Connection &connection, const SemanticModel &model, const SemanticMaterialization &materialization,
                   const SemanticMaterializationState &state, const map<string, idx_t> &watermark,
                   timestamp_t verified_at, const string &outcome, const string &detail);
//! Records the definition `model` gives a materialization in its metadata row, keeping its tables and refresh state
void UpdateStoredDefinition(Connection &connection, const SemanticModel &model,
                            const SemanticMaterialization &materialization);
void UpdateMetadata(Connection &connection, const SemanticMaterialization &materialization,
                    const SemanticMaterializationState &state, const map<string, idx_t> &watermark,
                    timestamp_t verified_at, const string &outcome, const string &detail);
//! What a materialization's stored tables record about themselves (in their comments, written with their rows): the
//! definition they were built from and the watermark of their rows. Read through a client's catalog, it is what that
//! client's transaction sees, which the metadata rows (read with a query) are not while a query is being bound.
struct SemanticStoredStamp {
	//! Empty: the tables were written before stamps were recorded
	string fingerprint;
	map<string, idx_t> watermark;

	bool Stamped() const {
		return !fingerprint.empty();
	}
};

//! Stamps the tables of a materialization (in the transaction writing them)
void StampMaterializationTables(Connection &connection, const SemanticMaterialization &materialization,
                                const map<string, idx_t> &watermark);
//! The stamp of `tables` as `context` sees them (unstamped unless they all have the same one); returns the first
//! table that is not visible, or empty
string ReadStoredStamp(ClientContext &context, const string &catalog, const string &schema,
                       const vector<string> &tables, SemanticStoredStamp &stamp);

//! The staged result of a refresh. Publish it only after its storage transaction commits.
struct SemanticMaterializationRefreshResult {
	map<string, idx_t> watermark;
	//! The watermark stamped on the stored tables once it commits
	map<string, idx_t> stored_watermark;
	timestamp_t verified_at;
	string outcome;
	string detail;

	void Publish(SemanticMaterializationState &state) const;
	string Describe(const string &name) const;
};

SemanticMaterializationRefreshResult BuildSemanticMaterialization(ClientContext &context, Connection &connection,
                                                                  const SemanticModel &model,
                                                                  SemanticMaterialization &materialization);
void DropSemanticMaterializationTables(Connection &connection, const SemanticMaterialization &materialization);
void DropStoredMaterialization(Connection &connection, const SemanticStoredMaterialization &stored);
void RenameStoredMaterializations(Connection &connection, const SemanticModel &model,
                                  const SemanticQualifiedName &previous_name, const string &storage_catalog);

} // namespace duckdb
