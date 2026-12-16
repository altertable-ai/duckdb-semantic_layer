//===----------------------------------------------------------------------===//
//                         DuckDB - semantic_layer
//
// semantic_time_zone.hpp
//
// The time setting (TimeZone and Calendar) a materialization stores values in.
// A value computed from a TIMESTAMP WITH TIME ZONE (a DATE cast, date_trunc, date_part, ...) depends on the setting of
// the session computing it: such a materialization records the setting it was built in.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/main/connection.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

namespace duckdb {

//! The TimeZone and Calendar settings (ICU) values are computed in
struct SemanticTimeSetting {
	string time_zone;
	string calendar;

	//! Whether there is no setting (no ICU: every value is UTC)
	bool Empty() const {
		return time_zone.empty();
	}
	//! `Europe/Paris`, or `Asia/Tokyo (japanese)` for a calendar other than gregorian
	string ToString() const;
};

//! How the stored values of a materialization depend on the time setting
struct SemanticTimeDependency {
	//! The setting they are computed in (and built, refreshed and read in)
	SemanticTimeSetting setting;
	//! The first expression whose value depends on it
	string reason;
};

//! The TimeZone / Calendar settings of the session; empty when the TimeZone setting does not exist
SemanticTimeSetting GetSessionTimeSetting(ClientContext &context);

//! The first expression of `statement` (bound without optimizing) whose value depends on the TimeZone or Calendar
//! setting (a cast from or to TIMESTAMP WITH TIME ZONE, a function of one that is not zone-independent, current_date
//! and the like), or an empty string
string FindTimeZoneDependency(ClientContext &context, const SelectStatement &statement);

//! Runs SET TimeZone and SET Calendar on `connection` (skipping an empty one), throwing the query's error
void ApplyTimeSetting(Connection &connection, const SemanticTimeSetting &setting);

//! Sets the TimeZone and Calendar of a connection shared with other work (ApplyTimeSetting) for the scope's lifetime,
//! then sets back those it had
class SemanticTimeSettingScope {
public:
	SemanticTimeSettingScope(Connection &connection, const SemanticTimeSetting &setting);
	~SemanticTimeSettingScope();

	SemanticTimeSettingScope(const SemanticTimeSettingScope &) = delete;
	SemanticTimeSettingScope &operator=(const SemanticTimeSettingScope &) = delete;

private:
	Connection &connection;
	SemanticTimeSetting previous;
};

} // namespace duckdb
