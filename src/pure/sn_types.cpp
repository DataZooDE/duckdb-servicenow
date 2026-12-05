#include "sn_types.hpp"

#include <cctype>

namespace duckdb {
namespace servicenow {

SnKind KindOf(const std::string &t, bool has_choices) {
	if (t == "reference" || t == "document_id") {
		return SnKind::REFERENCE;
	}
	if (t == "glide_list") {
		return SnKind::LIST;
	}
	if (t == "sys_class_name") {
		return SnKind::VARCHAR; // a dropdown in the dictionary, but a table name to everyone who queries it
	}
	if (has_choices || t == "choice") {
		return SnKind::CHOICE;
	}
	if (t == "integer") {
		return SnKind::INTEGER;
	}
	if (t == "longint") {
		return SnKind::BIGINT;
	}
	if (t == "decimal" || t == "float") {
		return SnKind::DOUBLE;
	}
	if (t == "currency" || t == "price") {
		return SnKind::CURRENCY;
	}
	if (t == "boolean") {
		return SnKind::BOOLEAN;
	}
	if (t == "glide_date_time" || t == "due_date") {
		return SnKind::TIMESTAMP;
	}
	if (t == "glide_date") {
		return SnKind::DATE;
	}
	if (t == "glide_time") {
		return SnKind::TIME;
	}
	if (t == "glide_duration" || t == "timer") {
		return SnKind::INTERVAL;
	}
	return SnKind::VARCHAR;
}

namespace {

bool Digits(const std::string &s, size_t pos, size_t n, int &out) {
	if (pos + n > s.size()) {
		return false;
	}
	out = 0;
	for (size_t i = pos; i < pos + n; i++) {
		if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
			return false;
		}
		out = out * 10 + (s[i] - '0');
	}
	return true;
}

// Howard Hinnant's days_from_civil.
int64_t DaysFromCivil(int y, int m, int d) {
	y -= m <= 2;
	const int64_t era = (y >= 0 ? y : y - 399) / 400;
	const int64_t yoe = y - era * 400;
	const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

bool IsLeap(int y) {
	return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
}

bool ParseDatePart(const std::string &s, size_t pos, int64_t &days) {
	int y, m, d;
	if (!Digits(s, pos, 4, y) || s[pos + 4] != '-' || !Digits(s, pos + 5, 2, m) || s[pos + 7] != '-' ||
	    !Digits(s, pos + 8, 2, d)) {
		return false;
	}
	static const int kDays[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	if (m < 1 || m > 12 || d < 1) {
		return false;
	}
	int max_d = kDays[m - 1] + (m == 2 && IsLeap(y) ? 1 : 0);
	if (d > max_d) {
		return false;
	}
	days = DaysFromCivil(y, m, d);
	return true;
}

bool ParseTimePart(const std::string &s, size_t pos, int64_t &seconds) {
	int h, mi, se;
	if (!Digits(s, pos, 2, h) || s[pos + 2] != ':' || !Digits(s, pos + 3, 2, mi) || s[pos + 5] != ':' ||
	    !Digits(s, pos + 6, 2, se)) {
		return false;
	}
	if (h > 23 || mi > 59 || se > 59) {
		return false;
	}
	seconds = h * 3600 + mi * 60 + se;
	return true;
}

bool ParseDateTimeSeconds(const std::string &s, int64_t &seconds) {
	if (s.size() != 19 || s[10] != ' ') {
		return false;
	}
	int64_t days, secs;
	if (!ParseDatePart(s, 0, days) || !ParseTimePart(s, 11, secs)) {
		return false;
	}
	seconds = days * 86400 + secs;
	return true;
}

std::string Trim(const std::string &s) {
	size_t b = s.find_first_not_of(" \t");
	if (b == std::string::npos) {
		return "";
	}
	size_t e = s.find_last_not_of(" \t");
	return s.substr(b, e - b + 1);
}

bool IsDecimal(const std::string &s) {
	size_t i = 0;
	if (i < s.size() && (s[i] == '-' || s[i] == '+')) {
		i++;
	}
	bool digits = false, dot = false;
	for (; i < s.size(); i++) {
		if (std::isdigit(static_cast<unsigned char>(s[i]))) {
			digits = true;
		} else if (s[i] == '.' && !dot) {
			dot = true;
		} else {
			return false;
		}
	}
	return digits;
}

} // namespace

bool ParseGlideDateTime(const std::string &s, int64_t &micros_utc) {
	int64_t secs;
	if (!ParseDateTimeSeconds(s, secs)) {
		return false;
	}
	micros_utc = secs * 1000000LL;
	return true;
}

bool ParseGlideDate(const std::string &s, int32_t &days_since_epoch) {
	int64_t days;
	if (s.size() != 10 || !ParseDatePart(s, 0, days)) {
		return false;
	}
	days_since_epoch = static_cast<int32_t>(days);
	return true;
}

bool ParseGlideTime(const std::string &s, int64_t &micros_of_day) {
	int64_t secs;
	if (s.size() == 8) {
		if (!ParseTimePart(s, 0, secs)) {
			return false;
		}
	} else if (s.size() == 19 && s[10] == ' ') {
		int64_t days;
		if (!ParseDatePart(s, 0, days) || !ParseTimePart(s, 11, secs)) {
			return false;
		}
	} else {
		return false;
	}
	micros_of_day = secs * 1000000LL;
	return true;
}

bool ParseGlideDuration(const std::string &s, int64_t &seconds) {
	return ParseDateTimeSeconds(s, seconds);
}

bool ParseStatsDuration(const std::string &s, int64_t &seconds) {
	const auto space = s.find(' ');
	const auto time = space == std::string::npos ? 0 : space + 1;
	int days = 0;
	if (s.size() != time + 8 || (time > 0 && (space == 0 || space > 8 || !Digits(s, 0, space, days))) ||
	    !ParseTimePart(s, time, seconds)) {
		return false;
	}
	seconds += int64_t(days) * 86400;
	return true;
}

bool ParseBoolean(const std::string &s, bool &out) {
	if (s == "true" || s == "1") {
		out = true;
		return true;
	}
	if (s == "false" || s == "0") {
		out = false;
		return true;
	}
	return false;
}

bool ParseCurrency(const std::string &s, Currency &out) {
	auto semi = s.find(';');
	std::string code, amount;
	if (semi == std::string::npos) {
		amount = s;
	} else {
		code = s.substr(0, semi);
		amount = s.substr(semi + 1);
	}
	if (!IsDecimal(amount)) {
		return false;
	}
	out.code = code;
	out.amount = amount;
	return true;
}

std::vector<std::string> SplitGlideList(const std::string &s) {
	std::vector<std::string> out;
	size_t start = 0;
	while (start <= s.size()) {
		auto comma = s.find(',', start);
		auto part = Trim(s.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
		if (!part.empty()) {
			out.push_back(part);
		}
		if (comma == std::string::npos) {
			break;
		}
		start = comma + 1;
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
