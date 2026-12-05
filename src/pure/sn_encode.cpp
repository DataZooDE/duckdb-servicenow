#include "sn_encode.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace duckdb {
namespace servicenow {

namespace {

constexpr int64_t kMicrosPerSecond = 1000000;
constexpr int64_t kSecondsPerDay = 86400;
constexpr int32_t kFirstDay = -719162; // 0001-01-01
constexpr int32_t kLastDay = 2932896;  // 9999-12-31

// Howard Hinnant's civil_from_days.
void CivilFromDays(int64_t z, int64_t &y, unsigned &m, unsigned &d) {
	z += 719468;
	const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	const unsigned doe = static_cast<unsigned>(z - era * 146097);
	const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	y = static_cast<int64_t>(yoe) + era * 400;
	const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	const unsigned mp = (5 * doy + 2) / 153;
	d = doy - (153 * mp + 2) / 5 + 1;
	m = mp < 10 ? mp + 3 : mp - 9;
	y += m <= 2;
}

int64_t FloorDiv(int64_t a, int64_t b) {
	int64_t q = a / b;
	return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}

std::string Date(int64_t days) {
	int64_t y;
	unsigned m, d;
	CivilFromDays(days, y, m, d);
	char buf[32];
	std::snprintf(buf, sizeof(buf), "%04lld-%02u-%02u", static_cast<long long>(y), m, d);
	return buf;
}

std::string Time(int64_t seconds_of_day) {
	char buf[16];
	std::snprintf(buf, sizeof(buf), "%02d:%02d:%02d", static_cast<int>(seconds_of_day / 3600),
	              static_cast<int>(seconds_of_day / 60 % 60), static_cast<int>(seconds_of_day % 60));
	return buf;
}

bool DateTimeFromSeconds(int64_t seconds, std::string &out, std::string &error) {
	const int64_t days = FloorDiv(seconds, kSecondsPerDay);
	const int64_t rest = seconds - days * kSecondsPerDay;
	auto text = Date(days) + " " + Time(rest);
	if (days < kFirstDay || days > kLastDay) {
		error = text + " is outside the years 1 to 9999 that ServiceNow stores";
		return false;
	}
	out = std::move(text);
	return true;
}

bool ReadsBack(const char *text, double value) {
	return std::strtod(text, nullptr) == value;
}

} // namespace

bool EncodeGlideDateTime(int64_t micros_utc, std::string &out, std::string &error) {
	error.clear();
	// whole seconds, towards the earlier one also before 1970
	const int64_t seconds = FloorDiv(micros_utc, kMicrosPerSecond);
	if (seconds < (kFirstDay - 1) * kSecondsPerDay) {
		error = "a date-time before the year 1 is not one ServiceNow stores";
		return false;
	}
	return DateTimeFromSeconds(seconds, out, error);
}

bool EncodeGlideDate(int32_t days_since_epoch, std::string &out, std::string &error) {
	error.clear();
	if (days_since_epoch < kFirstDay || days_since_epoch > kLastDay) {
		error = Date(days_since_epoch) + " is outside the years 1 to 9999 that ServiceNow stores";
		return false;
	}
	out = Date(days_since_epoch);
	return true;
}

bool EncodeGlideTime(int64_t micros_of_day, std::string &out, std::string &error) {
	error.clear();
	if (micros_of_day < 0 || micros_of_day > kSecondsPerDay * kMicrosPerSecond) {
		error = "a time of day must lie between 00:00:00 and 24:00:00";
		return false;
	}
	const int64_t seconds = micros_of_day / kMicrosPerSecond;
	out = Time(seconds == kSecondsPerDay ? kSecondsPerDay - 1 : seconds);
	return true;
}

bool EncodeGlideDuration(int32_t months, int32_t days, int64_t micros, std::string &out, std::string &error) {
	error.clear();
	if (months != 0) {
		error = "an interval with months has no fixed length: give it in days, for example INTERVAL 30 DAY";
		return false;
	}
	// in seconds first: days * 86400 and micros / 10^6 both fit easily, their product in microseconds may not
	const int64_t seconds = static_cast<int64_t>(days) * kSecondsPerDay + FloorDiv(micros, kMicrosPerSecond);
	if (seconds < 0) {
		error = "a negative interval is not a duration ServiceNow stores";
		return false;
	}
	return DateTimeFromSeconds(seconds, out, error);
}

bool EncodeDouble(double value, std::string &out, std::string &error) {
	error.clear();
	if (std::isnan(value)) {
		error = "NaN is not a number ServiceNow stores";
		return false;
	}
	if (std::isinf(value)) {
		error = "infinity is not a number ServiceNow stores";
		return false;
	}
	if (value == 0) {
		out = "0";
		return true;
	}
	// the fewest significant digits that read back as the same double
	char buf[512];
	int digits = 1;
	for (; digits < 17; digits++) {
		std::snprintf(buf, sizeof(buf), "%.*e", digits - 1, value);
		if (ReadsBack(buf, value)) {
			break;
		}
	}
	std::snprintf(buf, sizeof(buf), "%.*e", digits - 1, value);
	const int exponent = std::atoi(std::strchr(buf, 'e') + 1);
	// in fixed notation: as many decimals as those digits need after the point
	const int decimals = digits - 1 - exponent > 0 ? digits - 1 - exponent : 0;
	std::vector<char> fixed(static_cast<size_t>(decimals) + 340);
	std::snprintf(fixed.data(), fixed.size(), "%.*f", decimals, value);
	if (!ReadsBack(fixed.data(), value)) {
		error = "the number " + std::string(buf) + " has no exact decimal form here";
		return false;
	}
	out = fixed.data();
	return true;
}

bool EncodeList(const std::vector<std::string> &elements, std::string &out, std::string &error) {
	error.clear();
	std::string joined;
	for (size_t i = 0; i < elements.size(); i++) {
		if (elements[i].find(',') != std::string::npos) {
			error = "the list element '" + elements[i] + "' holds a comma: ServiceNow would read it as two elements";
			return false;
		}
		joined += (i ? "," : "") + elements[i];
	}
	out = std::move(joined);
	return true;
}

bool IsSysId(const std::string &s) {
	if (s.size() != 32) {
		return false;
	}
	for (char c : s) {
		if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
			return false;
		}
	}
	return true;
}

std::string SysIdFromBytes(const uint8_t (&bytes)[16]) {
	static const char hex[] = "0123456789abcdef";
	std::string out(32, '0');
	for (size_t i = 0; i < 16; i++) {
		out[2 * i] = hex[bytes[i] >> 4];
		out[2 * i + 1] = hex[bytes[i] & 0xf];
	}
	return out;
}

} // namespace servicenow
} // namespace duckdb
