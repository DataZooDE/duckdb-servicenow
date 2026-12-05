#pragma once
// Pure: the {"result": [...]} body of a Table API read, checked before anyone treats it as data.
#include <string>
#include <vector>

namespace duckdb_yyjson {
struct yyjson_doc;
struct yyjson_val;
} // namespace duckdb_yyjson

namespace duckdb {
namespace servicenow {

enum class ResultKind {
	OK,
	ERROR_BODY, // a 2xx that carries an error envelope, e.g. a request cancelled by a transaction quota
	BAD_SHAPE   // not JSON, or no "result" array
};

//! Owns the parsed document; the rows point into it.
class ResultDoc {
public:
	ResultDoc() = default;
	~ResultDoc();
	ResultDoc(const ResultDoc &) = delete;
	ResultDoc &operator=(const ResultDoc &) = delete;
	ResultDoc(ResultDoc &&other) noexcept;
	ResultDoc &operator=(ResultDoc &&other) noexcept;

	//! Replaces the content. On anything but OK there are no rows and `error` holds the instance's text.
	//! `one_object`: "result" may also be a single object, which is the one row then.
	ResultKind Parse(const std::string &body, std::string &error, bool one_object = false);

	std::vector<duckdb_yyjson::yyjson_val *> rows;

private:
	duckdb_yyjson::yyjson_doc *doc = nullptr;
};

} // namespace servicenow
} // namespace duckdb
