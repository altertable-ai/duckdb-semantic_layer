#include "semantic_time_zone.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {

static constexpr const char *TIME_ZONE_SETTING = "TimeZone";
static constexpr const char *CALENDAR_SETTING = "Calendar";
static constexpr const char *GREGORIAN_CALENDAR = "gregorian";

bool SemanticTimeSetting::IsGregorian() const {
	return calendar.empty() || StringUtil::CIEquals(calendar, GREGORIAN_CALENDAR);
}

string SemanticTimeSetting::ToString() const {
	if (IsGregorian()) {
		return time_zone;
	}
	return time_zone + " (" + calendar + ")";
}

SemanticTimeSetting GetSessionTimeSetting(ClientContext &context) {
	SemanticTimeSetting result;
	Value setting;
	if (!context.TryGetCurrentSetting(TIME_ZONE_SETTING, setting) || setting.IsNull()) {
		return result;
	}
	result.time_zone = setting.ToString();
	if (context.TryGetCurrentSetting(CALENDAR_SETTING, setting) && !setting.IsNull()) {
		result.calendar = setting.ToString();
	}
	if (result.calendar.empty()) {
		result.calendar = GREGORIAN_CALENDAR;
	}
	return result;
}

namespace {

bool IsTimeZoneType(const LogicalType &type) {
	return type.id() == LogicalTypeId::TIMESTAMP_TZ;
}

//! Functions of a TIMESTAMP WITH TIME ZONE whose result does not depend on the session's setting (an unknown function
//! is treated as dependent). timezone(<constant>, x) is checked separately.
bool IsZoneIndependentFunction(const string &name) {
	static const case_insensitive_set_t FUNCTIONS = {"epoch",    "epoch_ms", "epoch_us",    "epoch_ns",
	                                                 "greatest", "least",    "to_timestamp"};
	return FUNCTIONS.count(name) > 0;
}

//! Functions reading the current date or time in the session's zone
bool IsCurrentTimeFunction(const string &name) {
	static const case_insensitive_set_t FUNCTIONS = {
	    "current_date", "today",          "current_time",      "get_current_time",
	    "localtime",    "localtimestamp", "current_localtime", "current_localtimestamp"};
	return FUNCTIONS.count(name) > 0;
}

class TimeZoneDependencyFinder : public LogicalOperatorVisitor {
public:
	string reason;

	void VisitExpression(unique_ptr<Expression> *expression) override {
		if (reason.empty() && IsDependent(**expression)) {
			reason = (*expression)->ToString();
		}
		LogicalOperatorVisitor::VisitExpression(expression);
	}

private:
	static bool IsDependent(const Expression &expr) {
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
			return false;
		}
		auto &function = expr.Cast<BoundFunctionExpression>();
		if (BoundCastExpression::IsCast(function)) {
			auto source = BoundCastExpression::SourceType(function);
			auto &target = BoundCastExpression::TargetType(function);
			return source != target && (IsTimeZoneType(source) || IsTimeZoneType(target));
		}
		auto &name = function.Function().GetName().GetIdentifierName();
		if (IsCurrentTimeFunction(name)) {
			return true;
		}
		bool uses_time_zone = IsTimeZoneType(function.GetReturnType());
		for (auto &child : function.GetChildren()) {
			uses_time_zone = uses_time_zone || IsTimeZoneType(child->GetReturnType());
		}
		if (!uses_time_zone || IsZoneIndependentFunction(name)) {
			return false;
		}
		// timezone(<constant>, x) (x AT TIME ZONE <constant>)
		return !(StringUtil::CIEquals(name, "timezone") && function.GetChildren().size() == 2 &&
		         function.GetChildren()[0]->IsFoldable());
	}
};

} // namespace

string FindTimeZoneDependency(ClientContext &context, const SelectStatement &statement) {
	auto copy = statement.Copy();
	auto bound = Binder::CreateBinder(context)->Bind(*copy);
	TimeZoneDependencyFinder finder;
	finder.VisitOperator(*bound.plan);
	return finder.reason;
}

static void ApplyTimeSetting(Connection &connection, const SemanticTimeSetting &setting) {
	for (auto &entry :
	     {std::make_pair(TIME_ZONE_SETTING, setting.time_zone), std::make_pair(CALENDAR_SETTING, setting.calendar)}) {
		if (entry.second.empty()) {
			continue;
		}
		auto result = connection.Query(string("SET ") + entry.first + " = " + SQLString::ToString(entry.second));
		if (result->HasError()) {
			result->ThrowError();
		}
	}
}

SemanticTimeSettingScope::SemanticTimeSettingScope(Connection &connection, const SemanticTimeSetting &setting)
    : connection(connection), previous(GetSessionTimeSetting(*connection.context)) {
	ApplyTimeSetting(connection, setting);
}

SemanticTimeSettingScope::~SemanticTimeSettingScope() {
	try {
		ApplyTimeSetting(connection, previous);
	} catch (...) { // NOLINT: a destructor does not throw
		// SET fails only on a connection that can no longer run statements: the work sharing it fails as well
	}
}

} // namespace duckdb
