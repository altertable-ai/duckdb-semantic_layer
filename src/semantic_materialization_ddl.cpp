#include "semantic_materialization_storage.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"

namespace duckdb {

namespace {

//! DuckDB permits writing one native database per transaction. Prepare every storage catalog before committing
//! any, and keep each catalog's tables and metadata in the same transaction.
class MaterializationStorageChange {
public:
	explicit MaterializationStorageChange(ClientContext &context) : context(context) {
	}

	Connection &Storage(const string &catalog) {
		auto entry = connections.find(catalog);
		if (entry != connections.end()) {
			return *entry->second;
		}
		if (Catalog::GetCatalog(context, Identifier(catalog)).GetAttached().IsReadOnly()) {
			throw BinderException("database \"%s\" is read-only", catalog);
		}
		auto connection = make_uniq<Connection>(*context.db);
		connection->BeginTransaction();
		auto &result = *connection;
		connections.emplace(catalog, std::move(connection));
		return result;
	}

	//! The connection building materializations in `catalog`: its changes commit first
	Connection &Building(const string &catalog) {
		building.insert(catalog);
		return Storage(catalog);
	}

	//! Commits the databases where materializations are built first: if a later commit fails, the previous tables
	//! are still in place (and new tables already committed are reattached by the next build of the same definition)
	void Commit() {
		for (auto first : {true, false}) {
			for (auto &entry : connections) {
				if ((building.count(entry.first) > 0) == first) {
					entry.second->Commit();
				}
			}
		}
	}

private:
	ClientContext &context;
	map<string, unique_ptr<Connection>> connections;
	set<string> building;
};

//! The storage work of a transition
struct MaterializationWork {
	//! Materializations whose tables and records are dropped
	vector<shared_ptr<SemanticMaterialization>> removed;
	vector<SemanticStoredMaterialization> obsolete;
	//! Materializations built, and those whose definition is recorded with their tables kept
	vector<shared_ptr<SemanticMaterialization>> built;
	vector<shared_ptr<SemanticMaterialization>> redefined;
	bool renamed = false;
};

//! The materializations of `before` whose state `after` does not share
vector<shared_ptr<SemanticMaterialization>> Unshared(const shared_ptr<SemanticModel> &before,
                                                     const shared_ptr<SemanticModel> &after) {
	vector<shared_ptr<SemanticMaterialization>> result;
	if (!before) {
		return result;
	}
	for (auto &old : before->materializations) {
		bool shared = false;
		if (after) {
			for (auto &next : after->materializations) {
				shared = shared || old->state == next->state;
			}
		}
		if (!shared) {
			result.push_back(old);
		}
	}
	return result;
}

void Apply(ClientContext &context, const shared_ptr<SemanticModel> &before, const shared_ptr<SemanticModel> &after,
           const MaterializationWork &work, const std::function<void()> &placeholder) {
	auto retired = Unshared(before, after);
	// Keep in-flight refreshes out of the storage being removed, renamed or redefined. Only newly allocated states are
	// changed while staging; shared live states are invalidated after commit.
	set<SemanticMaterializationState *> protected_states;
	for (auto &materialization : retired) {
		protected_states.insert(materialization->state.get());
	}
	if (work.renamed) {
		for (auto &materialization : after->materializations) {
			protected_states.insert(materialization->state.get());
		}
	}
	for (auto &materialization : work.redefined) {
		protected_states.insert(materialization->state.get());
	}
	vector<unique_lock<mutex>> locks;
	for (auto *state : protected_states) {
		locks.emplace_back(state->refresh_lock);
	}
	MaterializationStorageChange change(context);
	// Reserve all writable storage boundaries before performing any changes.
	for (auto &materialization : work.removed) {
		change.Storage(materialization->storage_catalog);
	}
	for (auto &entry : work.obsolete) {
		change.Storage(entry.catalog);
	}
	for (auto &materialization : work.built) {
		change.Building(materialization->storage_catalog);
	}
	for (auto &materialization : work.redefined) {
		change.Storage(materialization->storage_catalog);
	}
	if (work.renamed) {
		for (auto &materialization : after->materializations) {
			change.Storage(materialization->storage_catalog);
		}
	}
	for (auto &materialization : work.removed) {
		DropSemanticMaterializationTables(change.Storage(materialization->storage_catalog), *materialization);
	}
	for (auto &entry : work.obsolete) {
		DropStoredMaterialization(change.Storage(entry.catalog), entry);
	}
	for (auto &materialization : work.redefined) {
		UpdateStoredDefinition(change.Storage(materialization->storage_catalog), *after, *materialization);
	}
	vector<pair<shared_ptr<SemanticMaterializationState>, SemanticMaterializationRefreshResult>> built;
	for (auto &materialization : work.built) {
		built.emplace_back(materialization->state,
		                   BuildSemanticMaterialization(context, change.Storage(materialization->storage_catalog),
		                                                *after, *materialization));
	}
	if (work.renamed) {
		set<string> catalogs;
		for (auto &materialization : after->materializations) {
			catalogs.insert(materialization->storage_catalog);
		}
		for (auto &catalog : catalogs) {
			RenameStoredMaterializations(change.Storage(catalog), *after, before->Name(), catalog);
		}
	}
	placeholder();
	change.Commit();
	for (auto &entry : built) {
		entry.second.Publish(*entry.first);
	}
	if (work.renamed) {
		for (auto &materialization : after->materializations) {
			lock_guard<mutex> guard(materialization->state->lock);
			materialization->state->owner = after->Name();
		}
	}
	for (auto &materialization : retired) {
		lock_guard<mutex> guard(materialization->state->lock);
		materialization->state->built = false;
		materialization->state->retired = true;
	}
}

} // namespace

void ApplyRestoredMaterializations(ClientContext &context, const shared_ptr<SemanticModel> &before,
                                   const shared_ptr<SemanticModel> &after,
                                   const vector<SemanticStoredMaterialization> &obsolete,
                                   const std::function<void()> &placeholder) {
	MaterializationWork work;
	work.obsolete = obsolete;
	Apply(context, before, after, work, placeholder);
}

void ApplyEditedMaterializations(ClientContext &context, const shared_ptr<SemanticModel> &before,
                                 const shared_ptr<SemanticModel> &after, const std::function<void()> &placeholder) {
	MaterializationWork work;
	work.removed = Unshared(before, after);
	if (after) {
		for (auto &materialization : after->materializations) {
			switch (ClassifyMaterializationChange(FindMaterialization(*before, materialization->name).get(),
			                                      *materialization)) {
			case SemanticMaterializationChange::ADDED:
			case SemanticMaterializationChange::REBUILT:
				work.built.push_back(materialization);
				break;
			case SemanticMaterializationChange::REDEFINED:
				work.redefined.push_back(materialization);
				break;
			case SemanticMaterializationChange::UNCHANGED:
				break;
			}
		}
		work.renamed = !StringUtil::CIEquals(before->Name().name, after->Name().name);
	}
	Apply(context, before, after, work, placeholder);
}

} // namespace duckdb
