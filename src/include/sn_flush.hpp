#pragma once
// The flush of staged changes at COMMIT: which changes go into which Batch API call, what each answer means for each change, and
// what COMMIT says. Pure: the executor in src/ext sends the requests (docs/design/phase-9-writes.md §5).
#include <cstddef>
#include <deque>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace duckdb {
namespace servicenow {

enum class ChangeOp { INSERT, UPDATE, DELETE };
//! How a change is sent: the Table API, a staging table's Import Set API (its transform map decides), or IRE.
enum class Route { TABLE, IMPORT_SET, IRE };
enum class Outcome { PENDING, APPLIED, REJECTED, UNKNOWN, SKIPPED };
//! How the stored value of a written field is compared with the one sent.
enum class Check { NONE, EXACT, NUMBER, INTEGER };
enum class Verification { NONE, MATCHED, DIFFERENT, UNVERIFIABLE };

const char *OpName(ChangeOp op);         // insert, update, delete
const char *OutcomeName(Outcome o);      // applied, rejected, unknown, skipped (pending: "")
const char *VerificationName(Verification v); // matched, different, unverifiable (none: "")

struct WrittenField {
	std::string name;
	std::string value; // as the Table API stores it ("" clears)
	Check check = Check::NONE;
};

struct Change {
	std::string table;
	ChangeOp op = ChangeOp::UPDATE;
	std::string sys_id;
	std::vector<WrittenField> fields;
	std::vector<std::string> points_to; // sys_ids in its reference and list values
	bool own_sys_id = false;              // INSERT: the user gave the sys_id (a record with it may have existed before)
	Route route = Route::TABLE;
	std::string data_source; // IRE

	Outcome status = Outcome::PENDING;
	Verification verification = Verification::NONE;
	int http_status = 0;
	std::string error_message;
	std::string error_detail;
	std::string target_table;     // import set, IRE: the record the transform map or IRE wrote
	std::string target_sys_id;
	std::string transform_status; // import set: inserted, updated, ignored, skipped, error (several: comma-separated)
	std::string ire_result;       // IRE: the item's answer, at most 4 KB
};

struct FlushLimits {
	size_t batch_size = 50;
	size_t max_bytes = size_t(4) << 20;
	int max_resends = 5; // as servicenow_max_retries
};

class Flush {
public:
	//! `redact` removes credentials from texts that came from the instance.
	Flush(std::vector<Change> changes, FlushLimits limits, std::function<std::string(const std::string &)> redact = nullptr);

	//! The next Batch API call: the changes in it and the JSON body. False when nothing is left to send.
	bool Next(std::vector<size_t> &batch, std::string &request_json);
	//! The batch call was answered 2xx with this body.
	void Answered(const std::vector<size_t> &batch, const std::string &response_json);
	//! The batch call was sent but it is not known what ran: a transport failure, a 5xx, an interrupt. Stops the flush.
	void Lost(const std::vector<size_t> &batch, const std::string &cause);
	//! The batch call was refused before anything ran (a 4xx on the call itself). Stops the flush.
	void Refused(const std::vector<size_t> &batch, int http_status, const std::string &text);
	//! Nothing could be sent at all (no client, no access). Stops the flush.
	void NotStarted(const std::string &why);
	//! COMMIT was cancelled between batches. Stops the flush.
	void Cancel();

	//! After the flush: unknown INSERTs and DELETEs, which a read of their sys_id can settle.
	std::vector<size_t> Unsettled() const;
	void ReadBack(size_t change, bool exists);

	const std::vector<Change> &Changes() const {
		return changes;
	}
	//! What COMMIT says; "" when it succeeds. `strict`: a value stored differently fails it too.
	std::string ErrorText(bool strict) const;

private:
	void Settle(size_t i, Outcome status, int http_status, std::string message, std::string detail = "");
	void Requeue(std::vector<size_t> again);
	void Stop(const std::string &why);
	void Verify(Change &c, const void *result);
	void DecodeImport(size_t change, int http_status, const std::string &body);
	void DecodeIre(size_t change, int http_status, const std::string &body);
	std::string Redacted(const std::string &text) const;

	std::vector<Change> changes;
	FlushLimits limits;
	std::function<std::string(const std::string &)> redact;
	std::deque<size_t> queue;
	std::vector<int> resends;
	std::set<std::string> inserted; // sys_ids that a staged INSERT creates
	std::set<std::string> broken;   // sys_ids with a change that did not end applied
	size_t batches = 0;
	bool stopped = false;
	bool cancelled = false;
	std::string unknown_cause;
	std::string refused_text;
	std::string not_started;
};

std::string Base64Encode(const std::string &in);
//! False if `in` is not Base64.
bool Base64Decode(const std::string &in, std::string &out);

} // namespace servicenow
} // namespace duckdb
