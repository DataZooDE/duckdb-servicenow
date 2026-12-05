#include "sn_error.hpp"

#include <algorithm>

#include "yyjson.hpp"

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

static ErrorKind KindFor(int status) {
	switch (status) {
	case 400:
		return ErrorKind::BAD_REQUEST;
	case 401:
		return ErrorKind::AUTH;
	case 403:
		return ErrorKind::REJECTED;
	case 404:
		return ErrorKind::NOT_FOUND;
	case 429:
		return ErrorKind::RATE_LIMITED;
	case 502:
	case 503:
	case 504:
		return ErrorKind::TRANSIENT;
	default:
		return status >= 500 ? ErrorKind::SERVER : ErrorKind::NONE;
	}
}

static std::string Str(yyjson_val *v) {
	return v && yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string();
}

static std::string Snippet(const std::string &body) {
	static const size_t max_len = 200;
	return body.size() <= max_len ? body : body.substr(0, max_len) + "...";
}

SnError ParseError(int http_status, const std::string &body) {
	SnError e;
	e.http_status = http_status;
	e.kind = KindFor(http_status);
	if (body.empty()) {
		e.message = "HTTP " + std::to_string(http_status) + " with empty body";
		return e;
	}
	auto doc = yyjson_read(body.data(), body.size(), 0);
	if (!doc) {
		auto first = body.find_first_not_of(" \t\r\n");
		bool html = first != std::string::npos && body[first] == '<';
		if (body.find("Hibernating") != std::string::npos || body.find("hibernating") != std::string::npos) {
			e.kind = ErrorKind::HIBERNATING;
			e.message = "instance is hibernating; wake it at developer.servicenow.com";
		} else if (html) {
			e.kind = ErrorKind::NOT_JSON;
			e.message = "expected JSON, got HTML (login page or proxy?)";
		} else {
			e.message = Snippet(body);
		}
		return e;
	}
	auto root = yyjson_doc_get_root(doc);
	auto err = yyjson_obj_get(root, "error");
	if (err && yyjson_is_obj(err)) {
		e.message = Str(yyjson_obj_get(err, "message"));
		e.detail = Str(yyjson_obj_get(err, "detail"));
	} else if (err && yyjson_is_str(err)) {
		e.message = Str(err);
		e.detail = Str(yyjson_obj_get(root, "error_description"));
	}
	if (e.message.empty()) {
		e.message = "HTTP " + std::to_string(http_status);
	}
	yyjson_doc_free(doc);
	return e;
}

std::string FormatError(const SnError &error, const std::string &method, const std::string &path) {
	std::string out = "ServiceNow " + std::to_string(error.http_status) + " on " + method + " " + path + ": " +
	                  error.message;
	if (!error.detail.empty()) {
		out += " (" + error.detail + ")";
	}
	return out;
}

std::string RedactSecrets(std::string text, const std::vector<std::string> &secrets) {
	auto ordered = secrets; // longest first: one secret may contain another
	std::sort(ordered.begin(), ordered.end(),
	          [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
	for (auto &secret : ordered) {
		if (secret.size() < 4) {
			continue;
		}
		for (size_t at = 0; (at = text.find(secret, at)) != std::string::npos; at += 3) {
			text.replace(at, secret.size(), "***");
		}
	}
	return text;
}

std::string JsonEscaped(const std::string &text) {
	std::string out;
	for (unsigned char c : text) {
		switch (c) {
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		default:
			if (c < 0x20) {
				static const char *hex = "0123456789abcdef";
				out += "\\u00";
				out += hex[c >> 4];
				out += hex[c & 15];
			} else {
				out += static_cast<char>(c);
			}
		}
	}
	return out;
}

bool IsRetryable(ErrorKind kind) {
	return kind == ErrorKind::RATE_LIMITED || kind == ErrorKind::TRANSIENT;
}

} // namespace servicenow
} // namespace duckdb

namespace duckdb {
namespace servicenow {

long RetryDelayMs(const std::string &retry_after, int attempt) {
	if (!retry_after.empty() && retry_after.find_first_not_of("0123456789") == std::string::npos &&
	    retry_after.size() <= 9) {
		long seconds = std::stol(retry_after);
		return seconds > 60 ? 60000 : seconds * 1000;
	}
	long delay = 500;
	for (int i = 0; i < attempt && delay < 30000; i++) {
		delay *= 2;
	}
	return delay > 30000 ? 30000 : delay;
}

} // namespace servicenow
} // namespace duckdb
