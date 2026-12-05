#include <catch2/catch_test_macros.hpp>
#include "sn_result.hpp"

#include <utility>

using namespace duckdb::servicenow;

TEST_CASE("only a result array is data", "[result]") {
	ResultDoc d;
	std::string err;
	CHECK(d.Parse(R"({"result": [{"a": "1"}, {"a": "2"}]})", err) == ResultKind::OK);
	CHECK(d.rows.size() == 2);
	CHECK(d.Parse(R"({"result": []})", err) == ResultKind::OK);
	CHECK(d.rows.empty());
	for (auto &bad : {R"({"result": null})", R"({"result": {"a": 1}})", R"({})", R"([])", "", "<html>", R"({"result": [)"}) {
		INFO(bad);
		CHECK(d.Parse(bad, err) == ResultKind::BAD_SHAPE);
		CHECK(d.rows.empty());
	}
}

TEST_CASE("an error envelope wins over a result", "[result]") {
	ResultDoc d;
	std::string err;
	CHECK(d.Parse(R"({"result": [{"a": 1}], "error": {"message": "Transaction cancelled", "detail": "too long"}, "status": "failure"})", err) ==
	      ResultKind::ERROR_BODY);
	CHECK(err == "Transaction cancelled (too long)");
	CHECK(d.rows.empty());
	CHECK(d.Parse(R"({"status": "failure", "result": []})", err) == ResultKind::ERROR_BODY);
	CHECK(err == "status failure");
	CHECK(d.Parse(R"({"result": [], "error": null})", err) == ResultKind::OK);
}

TEST_CASE("moving a document keeps its rows valid", "[result]") {
	ResultDoc a, b;
	std::string err;
	a.Parse(R"({"result": [{"a": "1"}]})", err);
	b = std::move(a);
	CHECK(b.rows.size() == 1);
	ResultDoc c(std::move(b));
	CHECK(c.rows.size() == 1);
}

TEST_CASE("a single object is a row only where it is expected", "[result]") {
	std::string error;
	ResultDoc doc;
	CHECK(doc.Parse(R"({"result":{"stats":{"count":"3"}}})", error) == ResultKind::BAD_SHAPE);
	CHECK(doc.Parse(R"({"result":{"stats":{"count":"3"}}})", error, true) == ResultKind::OK);
	CHECK(doc.rows.size() == 1);
	CHECK(doc.Parse(R"({"result":[]})", error, true) == ResultKind::OK);
	CHECK(doc.rows.empty());
	CHECK(doc.Parse(R"({"result":"x"})", error, true) == ResultKind::BAD_SHAPE);
}
