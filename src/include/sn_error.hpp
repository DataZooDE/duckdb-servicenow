#pragma once
// Pure: ServiceNow error envelopes -> one error shape and message format.
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

enum class ErrorKind { NONE, AUTH, FORBIDDEN, REJECTED, NOT_FOUND, BAD_REQUEST, RATE_LIMITED, TRANSIENT, SERVER,
	                   HIBERNATING, NOT_JSON };

struct SnError {
	int http_status = 0;
	ErrorKind kind = ErrorKind::NONE;
	std::string message;
	std::string detail;
};

//! Parse a response body: Table API {"error":{message,detail},"status":"failure"},
//! OAuth {"error","error_description"}, or a non-JSON body (HTML login / hibernation page).
SnError ParseError(int http_status, const std::string &body);

//! "ServiceNow <status> on <METHOD> <path>: <message>[ (<detail>)]"
std::string FormatError(const SnError &error, const std::string &method, const std::string &path);

bool IsRetryable(ErrorKind kind);

//! Milliseconds to wait before retry number `attempt` (0-based): Retry-After seconds if given (max 60 s),
//! else 500 ms * 2^attempt capped at 30 s.
long RetryDelayMs(const std::string &retry_after, int attempt);

//! Replaces every occurrence of the secrets by "***". Secrets shorter than 4 characters are ignored.
std::string RedactSecrets(std::string text, const std::vector<std::string> &secrets);

//! `text` as the inside of a JSON string, escaped as JSON writers do.
std::string JsonEscaped(const std::string &text);

} // namespace servicenow
} // namespace duckdb
