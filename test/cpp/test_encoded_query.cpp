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

static std::string Groups(const std::string &encoded) {
	std::string out;
	for (auto &g : QueryGroups(encoded)) {
		out += "[" + g + "]";
	}
	return out;
}

TEST_CASE("the groups of a query that ^NQ joins with OR", "[encoded_query]") {
	CHECK(Groups("") == "[]");
	CHECK(Groups("active=true") == "[active=true]");
	CHECK(Groups("a=1^ORb=2^NQc=3") == "[a=1^ORb=2][c=3]");
	CHECK(Groups("a=1^NQ b=2^ NQc=3") == "[a=1][ b=2][c=3]");
	CHECK(Groups("a=x^^NQb=2") == "[a=x^^NQb=2]");       // a '^' in a value
	CHECK(Groups("a=x^^^NQb=2") == "[a=x^^][b=2]");       // a value that ends with '^'
	CHECK(Groups("a=1^NQ") == "[a=1][]");                 // an empty group is reported, not dropped
	CHECK(Groups("NQa=1") == "[a=1]");                    // NQ in front of the first condition joins nothing
	CHECK(Groups("a=1^RLQUERYtask_sla.task,>=1^stage=x^NQstage=y^ENDRLQUERY^NQb=2") ==
	      "[a=1^RLQUERYtask_sla.task,>=1^stage=x^NQstage=y^ENDRLQUERY][b=2]");
}

TEST_CASE("a condition for the whole query goes into every group", "[encoded_query]") {
	// ^NQ starts a new query that is OR'ed with the ones before: a condition at the end belongs to the last group only
	// (on an instance, 2026-12-05: sys_id>X at the end returned 18 records where 9 were right)
	CHECK(AndEachGroup("", "c=1") == "c=1");
	CHECK(AndEachGroup("a=1", "") == "a=1");
	CHECK(AndEachGroup("a=1", "c=1") == "a=1^c=1");
	CHECK(AndEachGroup("a=1^NQb=2", "c=1^d=2") == "a=1^c=1^d=2^NQb=2^c=1^d=2");
	CHECK(AndEachGroup("a=1^ORb=2^NQe=3", "c=1") == "a=1^ORb=2^c=1^NQe=3^c=1"); // OR binds tighter than ^
	CHECK(AndEachGroup("a=x^^NQb=2", "c=1") == "a=x^^NQb=2^c=1");
	CHECK(AndEachGroup("a=x^^", "c=1") == "a=x^^^c=1"); // a value that ends with '^'

}

TEST_CASE("a copied list filter without its sort order", "[encoded_query]") {
	// "Copy query" on a list includes how the list is sorted and grouped; that does not change which records match
	CHECK(WithoutOrdering("") == "");
	CHECK(WithoutOrdering("active=true") == "active=true");
	CHECK(WithoutOrdering("active=true^ORDERBYDESCsys_updated_on") == "active=true");
	CHECK(WithoutOrdering("ORDERBYnumber") == "");
	CHECK(WithoutOrdering("active=true^GROUPBYpriority^ORDERBYnumber^NQcategory=network^ORDERBYDESCnumber") == "active=true^NQcategory=network");
	CHECK(WithoutOrdering("short_description=a^^ORDERBYb") == "short_description=a^^ORDERBYb"); // in a value
	CHECK(WithoutOrdering("a=1^RLQUERYtask_sla.task,>=1^ORDERBYx^ENDRLQUERY") == "a=1^RLQUERYtask_sla.task,>=1^ORDERBYx^ENDRLQUERY");
	CHECK(WithoutOrdering("a=1^ ORDERBYnumber") == "a=1");
	CHECK(WithoutOrdering("a=1^NQORDERBYx^b=2") == "a=1^NQb=2"); // the groups stay apart
	CHECK(WithoutOrdering("a=1^NQGROUPBYx") == "a=1");
}

static std::string Normal(const std::string &encoded) {
	std::string out, error;
	return NormalizeQuery(encoded, out, error) ? out : "error: " + error;
}

TEST_CASE("a pasted query in the form the scan can add conditions to", "[encoded_query]") {
	// measured on an instance (2026-12-05): an empty term, EQ anywhere and a leading NQ change nothing;
	// "a^^b" is a '^' in the value of a, so a condition appended after a trailing '^' would become part of a value
	CHECK(Normal("") == "");
	CHECK(Normal("active=true") == "active=true");
	CHECK(Normal("active=true^") == "active=true");
	CHECK(Normal("^active=true^^priority=1^") == "active=true^^priority=1");
	CHECK(Normal("active=true^ ^priority=1") == "active=true^priority=1");
	CHECK(Normal("active=true^EQ^priority=1^ EQ ") == "active=true^priority=1");
	CHECK(Normal("NQactive=true^NQ priority=1") == "active=true^NQ priority=1");
	CHECK(Normal("a=x^^") == "a=x^^");    // the value is "x^"
	CHECK(Normal("a=x^^^") == "a=x^^");   // ... and then an empty term
	CHECK(Normal("a=EQ^b=NQ") == "a=EQ^b=NQ");
	CHECK(Normal("a=1^RLQUERYt.task,>=1^^b=2^ENDRLQUERY") == "a=1^RLQUERYt.task,>=1^^b=2^ENDRLQUERY");
	// an instance ignores a bare NQ and ANDs what follows: almost certainly not what was meant
	CHECK(Normal("active=true^NQ") == "error: ^NQ must be followed directly by a condition (term 2)");
	CHECK(Normal("active=true^NQ^priority=1") == "error: ^NQ must be followed directly by a condition (term 2)");
	CHECK(Normal("active=true^ NQ ") == "error: ^NQ must be followed directly by a condition (term 2)");
}
