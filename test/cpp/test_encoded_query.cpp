#include "sn_encoded_query.hpp"

#include <catch2/catch_test_macros.hpp>

using namespace duckdb::servicenow; // NOLINT

//! "?": not readable
static std::string Fields(const std::string &encoded) {
	std::string out;
	for (auto &f : QueryFields(encoded)) {
		out += (out.empty() ? "" : " ") + f.path + (f.readable ? "" : "?");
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
	CHECK(Fields("assigned_toDYNAMIC90d1921e5f510100a9ad2572f2b477fe^u_2fa=1") == "assigned_to u_2fa");
	CHECK(Fields("close_codeISEMPTY^resolved_byISNOTEMPTY") == "close_code resolved_by");
	CHECK(Fields("GOTOnumber>=INC1") == "number");
	CHECK(Fields("impact=") == "impact"); // is empty
}

TEST_CASE("every operator an instance knows", "[encoded_query]") {
	for (auto condition :
	     {"f=1", "f!=1", "f<1", "f<=1", "f>1", "f>=1", "fIN1", "fNOT IN1", "fLIKEa", "fNOT LIKEa", "fCONTAINSa", "fSTARTSWITHa", "fENDSWITHa", "fISEMPTY",
	      "fISNOTEMPTY", "fEMPTYSTRING", "fANYTHING", "fBETWEEN1@2", "fSAMEASg", "fNSAMEASg", "fGT_FIELDg", "fLT_FIELDg", "fGT_OR_EQUALS_FIELDg",
	      "fLT_OR_EQUALS_FIELDg", "fDYNAMICx", "fONToday@javascript:gs.beginningOfToday()@javascript:gs.endOfToday()", "fNOTONToday@a@b", "fRELATIVEGE@month@ago@3",
	      "fDATEPARTMonday@javascript:gs.datePart('dayofweek','monday','EE')", "fMORETHANg@hour@before@1", "fLESSTHANg@hour@before@1", "fVALCHANGES",
	      "fCHANGESFROM1", "fCHANGESTO1", "fMATCH_PATa*", "fMATCH_RGXa.*", "fINSTANCEOFtask"}) {
		INFO(condition);
		CHECK(Fields(condition) == "f");
	}
}

TEST_CASE("spaces and line breaks around names and operators do not matter to an instance", "[encoded_query]") {
	CHECK(Fields(" active = true^ priority=1^\n\tstate IN 1,2^OR impact=1^ORDERBY number") == "active priority state impact number");
}

TEST_CASE("what an instance would ignore is reported", "[encoded_query]") {
	CHECK(Fields("Priority=1") == "Priority"); // field names are lower case
	CHECK(Fields("PriorityIN1,2") == "Priority");
	CHECK(Fields("StateISEMPTY") == "State");
	CHECK(Fields("activeTypo=true^stateId=6") == "activeTypo stateId");
	CHECK(Fields("active") == "active?"); // no operator
	CHECK(Fields("Active") == "Active?");
	CHECK(Fields("a=1^ORactive^NQactive") == "a active? active?");
	CHECK(Fields("stateEQUALS1^stateNOTIN1^statein1^stateIs1^stateISNOT1^state*1") == "state? state? statein1? state? state? state?");
	CHECK(Fields("state<>1^state==1") == "state? state?"); // read as "< '>1'" and "= '=1'": nothing matches
	CHECK(Fields("=1^\xC3\xBC=1") == "? ?");
}

TEST_CASE("what is not a condition on this table is left alone", "[encoded_query]") {
	CHECK(Fields("123TEXTQUERY321=printer") == "");
	CHECK(Fields("JOINincident.sys_id=task.parent!active=true") == "");
	CHECK(Fields("RLQUERYincident.caller_id,>0^priority=1^ORstateIN1,2^ENDRLQUERY^nope=1") == "nope");
	CHECK(Fields("a=1^SUBQUERYsys_id,caller_id,incident^only_there=true^ENDSUBQUERY^b=1") == "a b");
	CHECK(Fields("short_descriptionLIKEa^^b=c^active=true") == "short_description active"); // ^^ is an escaped ^
}

TEST_CASE("any text is survived", "[encoded_query]") {
	for (auto text : {"^", "^^^", "^OR", "^NQ", "=", "ORDERBY", "^ORDERBY^", "ORDERBYDESC", "^OR^OR=", "..=1", "RLQUERY", "   ", "a", "A", "aIN"}) {
		QueryFields(text);
	}
}
