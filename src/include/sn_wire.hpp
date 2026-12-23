#pragma once
// What all requests of this process share, over datazoo-http: open connections, one governor per instance, TLS set-ups. And what
// an attempt without an answer means in our words.
#include "duckdb.hpp"
#include "sn_secret.hpp"

#include "datazoo/http/httplib_transport.hpp"
#include "datazoo/http/exchange.hpp"

#include <map>
#include <memory>
#include <mutex>

namespace duckdb {
namespace servicenow {

namespace http = datazoo::http;

class Wire {
public:
	//! Never destroyed: OpenSSL may be gone before static destructors run. A forked child gets its own, because it must neither
	//! use the parent's connections nor wait for a lock another thread held at that moment.
	static Wire &Get();

	http::ConnectionPool pool;

	//! One per instance, kept for good: a pause it asked for outlives the query that ran into it.
	shared_ptr<http::SharedGovernor> GovernorOf(const string &base);
	//! Throws std::invalid_argument for certificates that cannot be used.
	std::shared_ptr<http::Transport> TransportOf(const http::TransportConfig &config);

private:
	Wire();
	struct Cached {
		std::shared_ptr<http::Transport> transport;
		http::TimePoint made;
	};
	std::mutex lock;
	std::map<string, shared_ptr<http::SharedGovernor>> governors;
	std::map<string, Cached> transports; // by a hash of their configuration
};

//! Trust store, client certificate and proxy for requests to `instance`: read now, from the setting, the secret and the
//! environment. Throws std::invalid_argument for a CA file or certificate that cannot be used.
std::shared_ptr<http::Transport> OpenTransport(ClientContext &context, const InstanceUrl &instance, const string &ca_file,
                                               const string &client_cert_path = string(), const string &client_key_path = string());

//! "ServiceNow request GET /api/x failed after 2 attempts: ..." with what to do about it, for an attempt without an answer.
string TransportText(const string &method, const string &target, const http::Attempt &attempt, int attempts, bool secure);
//! The proxy answered with a refusal that will not change by itself (407, 403), unlike a 502 when it does not reach the instance.
bool RefusedByProxy(const http::Attempt &attempt);
//! Only why: "Failed to read connection".
string TransportReason(const http::Attempt &attempt);
//! The same as TransportText for a transport that could not be made.
string TrustText(const string &method, const string &target);

} // namespace servicenow
} // namespace duckdb
