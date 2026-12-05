#include "sn_result.hpp"

#include "yyjson.hpp"

#include <utility>

using namespace duckdb_yyjson; // NOLINT

namespace duckdb {
namespace servicenow {

ResultDoc::~ResultDoc() {
	if (doc) {
		yyjson_doc_free(doc);
	}
}

ResultDoc::ResultDoc(ResultDoc &&other) noexcept
    : rows(std::move(other.rows)), doc(std::exchange(other.doc, nullptr)) {
}

ResultDoc &ResultDoc::operator=(ResultDoc &&other) noexcept {
	std::swap(rows, other.rows);
	std::swap(doc, other.doc);
	return *this;
}

static std::string Str(yyjson_val *v) {
	return v && yyjson_is_str(v) ? std::string(yyjson_get_str(v), yyjson_get_len(v)) : std::string();
}

ResultKind ResultDoc::Parse(const std::string &body, std::string &error, bool one_object) {
	rows.clear();
	error.clear();
	if (doc) {
		yyjson_doc_free(doc);
	}
	doc = yyjson_read(body.data(), body.size(), 0);
	auto root = doc ? yyjson_doc_get_root(doc) : nullptr;
	auto err = yyjson_obj_get(root, "error");
	auto status = Str(yyjson_obj_get(root, "status"));
	if ((err && !yyjson_is_null(err)) || status == "failure") {
		error = yyjson_is_str(err) ? Str(err) : Str(yyjson_obj_get(err, "message"));
		auto detail = Str(yyjson_obj_get(err, "detail"));
		if (!detail.empty() && detail != error) {
			error += (error.empty() ? "" : " ") + ("(" + detail + ")");
		}
		if (error.empty()) {
			error = status.empty() ? "no message" : "status " + status;
		}
		return ResultKind::ERROR_BODY;
	}
	auto result = yyjson_obj_get(root, "result");
	if (one_object && result && yyjson_is_obj(result)) {
		rows.push_back(result);
		return ResultKind::OK;
	}
	if (!result || !yyjson_is_arr(result)) {
		return ResultKind::BAD_SHAPE;
	}
	rows.reserve(yyjson_arr_size(result));
	size_t idx, max;
	yyjson_val *row;
	yyjson_arr_foreach(result, idx, max, row) {
		rows.push_back(row);
	}
	return ResultKind::OK;
}

} // namespace servicenow
} // namespace duckdb
