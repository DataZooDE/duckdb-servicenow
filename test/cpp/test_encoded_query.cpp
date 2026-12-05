#include "sn_encoded_query.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace duckdb::servicenow; // NOLINT

static std::string Fields(const std::string &encoded) {
	std::string out;
	for (auto &f : QueryFields(encoded)) {
		out += (out.empty() ? "" : " ") + f.path + (f.is_condition ? "" : "?");
	}
	return out;
}

TEST_CASE("fields of a hand-written encoded query", "[encoded_query]") {
	CHECK(Fields("") == "");
	CHECK(Fields("active=true") == "active");
	CHECK(Fields("active=true^priority<=2^short_descriptionLIKEa=b") == "active priority short_description");
	CHECK(Fields("numberINa,b^ORpriority!=1^NQstateNOT IN1,2") == "number priority state");
	CHECK(Fields("caller_id.department.nameSTARTSWITHIT^EQ") == "caller_id.department.name");
	CHECK(Fields("active=true^ORDERBYDESCopened_at^ORDERBYnumber^GROUPBYstate") == "active opened_at number state");
	CHECK(Fields("opened_atONToday@javascript:gs.beginningOfToday()@javascript:gs.endOfToday()") == "opened_at");
	CHECK(Fields("assigned_toDYNAMIC90d1921e5f510100a9ad2572f2b477fe^u_2fa=1") == "assigned_to u_2fa");
	CHECK(Fields("close_codeISEMPTY^resolved_byISNOTEMPTY") == "close_code resolved_by");
	CHECK(Fields("GOTOnumber>=INC1") == "number");
}

TEST_CASE("names an instance would not know are reported too", "[encoded_query]") {
	CHECK(Fields("Priority=1") == "Priority");           // field names are lower case
	CHECK(Fields("priority =1") == "priority?");         // a space before the operator
	CHECK(Fields("active") == "active?");                // no operator
	CHECK(Fields("a=1^ORactive^NQactive") == "a active? active?");
}

TEST_CASE("what is not a condition on a field is left alone", "[encoded_query]") {
	CHECK(Fields("123TEXTQUERY321=printer") == "");
	CHECK(Fields("RLQUERYincident.caller_id,>0^active=true^ENDRLQUERY") == "active");
	CHECK(Fields("JOINincident.sys_id=task.parent!active=true") == "");
	CHECK(Fields("SUBQUERYsys_id,caller_id,incident^active=true^ENDSUBQUERY") == "active");
	CHECK(Fields("short_descriptionLIKEa^^b=c^active=true") == "short_description active"); // ^^ is an escaped ^
}

TEST_CASE("any text is survived", "[encoded_query]") {
	for (auto text : {"^", "^^^", "^OR", "^NQ", "=", "ORDERBY", "^ORDERBY^", "ORDERBYDESC", "\xC3\xBC=1", "^OR^OR=", "..=1"}) {
		QueryFields(text);
	}
}
