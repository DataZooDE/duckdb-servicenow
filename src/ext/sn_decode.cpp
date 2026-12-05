#include "sn_decode.hpp"
#include "sn_meta.hpp"
#include "sn_types.hpp"
#include "sn_url.hpp"

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "yyjson.hpp"

#include <cerrno>
#include <cstdlib>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

string Text(yyjson_val *v) {
	if (!v) {
		return "";
	}
	if (yyjson_is_str(v)) {
		return string(yyjson_get_str(v), yyjson_get_len(v));
	}
	if (yyjson_is_bool(v)) {
		return yyjson_get_bool(v) ? "true" : "false";
	}
	if (yyjson_is_int(v)) {
		return std::to_string(yyjson_get_sint(v));
	}
	if (yyjson_is_real(v)) {
		return std::to_string(yyjson_get_real(v));
	}
	return "";
}

bool ParseInt(const string &s, int64_t &out) {
	if (s.empty()) {
		return false;
	}
	errno = 0;
	char *end = nullptr;
	auto v = std::strtoll(s.c_str(), &end, 10);
	if (errno || *end) {
		return false;
	}
	out = v;
	return true;
}

bool ParseDouble(const string &s, double &out) {
	if (s.empty()) {
		return false;
	}
	errno = 0;
	char *end = nullptr;
	out = std::strtod(s.c_str(), &end);
	return !errno && !*end;
}

Value ListOf(const std::vector<std::string> &items) {
	vector<Value> values;
	for (auto &i : items) {
		values.emplace_back(i);
	}
	return Value::LIST(LogicalType::VARCHAR, std::move(values));
}

Value Decode(const ColumnSpec &c, const string &raw, const string *display, const string &base_url, bool &failed) {
	failed = false;
	if (raw.empty()) {
		return Value(LogicalTypeOf(c.kind));
	}
	auto fail = [&]() {
		failed = true;
		return Value(LogicalTypeOf(c.kind));
	};
	auto link_of = [&](const string &id) {
		return c.reference.empty() ? Value() : Value(base_url + TablePath(c.reference, "") + "/" + id);
	};
	switch (c.kind) {
	case SnKind::VARCHAR:
		return Value(raw);
	case SnKind::BOOLEAN: {
		bool b;
		return ParseBoolean(raw, b) ? Value::BOOLEAN(b) : fail();
	}
	case SnKind::INTEGER: {
		int64_t v;
		if (!ParseInt(raw, v) || v < NumericLimits<int32_t>::Minimum() || v > NumericLimits<int32_t>::Maximum()) {
			return fail();
		}
		return Value::INTEGER(static_cast<int32_t>(v));
	}
	case SnKind::BIGINT: {
		int64_t v;
		return ParseInt(raw, v) ? Value::BIGINT(v) : fail();
	}
	case SnKind::DOUBLE: {
		double v;
		return ParseDouble(raw, v) ? Value::DOUBLE(v) : fail();
	}
	case SnKind::CURRENCY: {
		Currency cur;
		if (!ParseCurrency(raw, cur)) {
			return fail();
		}
		Value amount;
		try { // DefaultTryCastAs differs between 1.5 and 2.0
			amount = Value(cur.amount).DefaultCastAs(LogicalType::DECIMAL(20, 4));
		} catch (std::exception &) {
			return fail();
		}
		child_list_t<Value> s = {{"amount", amount}, {"currency", cur.code.empty() ? Value() : Value(cur.code)}};
		return Value::STRUCT(std::move(s));
	}
	case SnKind::TIMESTAMP: {
		int64_t us;
		return ParseGlideDateTime(raw, us) ? Value::TIMESTAMPTZ(timestamp_tz_t(us)) : fail();
	}
	case SnKind::DATE: {
		int32_t days;
		return ParseGlideDate(raw, days) ? Value::DATE(date_t(days)) : fail();
	}
	case SnKind::TIME: {
		int64_t us;
		return ParseGlideTime(raw, us) ? Value::TIME(dtime_t(us)) : fail();
	}
	case SnKind::INTERVAL: {
		int64_t secs;
		if (!ParseGlideDuration(raw, secs)) {
			return fail();
		}
		interval_t i;
		i.months = 0;
		i.days = static_cast<int32_t>(secs / 86400);
		i.micros = (secs % 86400) * Interval::MICROS_PER_SEC;
		return Value::INTERVAL(i);
	}
	case SnKind::REFERENCE:
	case SnKind::CHOICE: {
		child_list_t<Value> s = {{"value", Value(raw)},
		                         {"display", display && !display->empty() ? Value(*display) : Value()},
		                         {"link", c.kind == SnKind::REFERENCE ? link_of(raw) : Value()}};
		return Value::STRUCT(std::move(s));
	}
	case SnKind::LIST: {
		auto ids = SplitGlideList(raw);
		vector<Value> links;
		for (auto &id : ids) {
			links.push_back(c.reference.empty() ? Value() : link_of(id));
		}
		child_list_t<Value> s = {{"value", ListOf(ids)},
		                         {"display", display && !display->empty() ? ListOf(SplitGlideList(*display)) : Value()},
		                         {"link", c.reference.empty() ? Value() : Value::LIST(LogicalType::VARCHAR, links)}};
		return Value::STRUCT(std::move(s));
	}
	}
	return Value(raw);
}

} // namespace servicenow
} // namespace duckdb
