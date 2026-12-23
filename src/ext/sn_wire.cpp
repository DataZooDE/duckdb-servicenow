#include "sn_wire.hpp"

#include "sn_http.hpp"
#include "sn_oauth.hpp"
#include "sn_proxy.hpp"

#include <openssl/bio.h>
#include <openssl/err.h>

#include <atomic>
#include <cstdlib>
#ifndef _WIN32
#include <pthread.h>
#endif

namespace duckdb {
namespace servicenow {

namespace {
constexpr std::chrono::minutes kTransportAge {5}; // a changed system trust store is noticed then
constexpr size_t kMaxTransports = 16;

string EnvOr(const char *name) {
	auto v = std::getenv(name);
	return v ? string(v) : string();
}

http::ConnectionPool::Limits PoolLimits() {
	http::ConnectionPool::Limits limits;
	auto ms = EnvOr("SERVICENOW_POOL_IDLE_MS"); // for tests
	if (!ms.empty()) {
		limits.idle_time = std::chrono::milliseconds(std::atoi(ms.c_str()));
	}
	return limits;
}

//! As OpenSSL opens it, so that a path means what it always meant.
string ReadCaFile(const string &path) {
	string out;
	std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(), "rb"), BIO_free);
	char buffer[16384];
	for (int n; file && (n = BIO_read(file.get(), buffer, sizeof(buffer))) > 0;) {
		out.append(buffer, static_cast<size_t>(n));
	}
	ERR_clear_error();
	if (out.empty()) {
		throw std::invalid_argument("the CA file cannot be read");
	}
	return out;
}

bool StartsWith(const string &text, const char *start) {
	return StringUtil::StartsWith(text, start);
}

string Failed(const string &method, const string &target, int attempts, const string &reason) {
	return "ServiceNow request " + method + " " + target.substr(0, target.find('?')) + " failed" +
	       (attempts > 1 ? " after " + std::to_string(attempts) + " attempts" : string()) + ": " + reason + ". ";
}

const char *const kTlsAdvice = "If the instance or a proxy uses a private CA, name its certificate file in servicenow_ca_cert_file. If the "
                               "instance requires a client certificate (mTLS), give the secret CLIENT_CERT_PATH and CLIENT_KEY_PATH, and "
                               "check that the instance trusts that certificate";
} // namespace

bool RefusedByProxy(const http::Attempt &a) {
	return a.failure == http::Failure::CONNECT && StartsWith(a.error, "the proxy ") && !StringUtil::Contains(a.error, "(status 5");
}

//! Why there is no answer. The words are httplib's, which users know from earlier versions.
string TransportReason(const http::Attempt &a) {
	switch (a.failure) {
	case http::Failure::RESOLVE:
	case http::Failure::CONNECT:
		if (StartsWith(a.error, "the proxy ")) { // it answered, but not with a connection
			return a.error;
		}
		return StringUtil::EndsWith(a.error, "no answer in time") ? "Connection timed out" : "Could not establish connection";
	case http::Failure::TLS:
		return StartsWith(a.error, "the certificate is not for ") ? "SSL server hostname verification failed"
		       : StartsWith(a.error, "the certificate of ")       ? "SSL server verification failed"
		                                                          : "SSL connection failed";
	case http::Failure::SEND:
		return "Failed to write connection";
	case http::Failure::RECEIVE:
		return "Failed to read connection";
	case http::Failure::DEADLINE:
		return StartsWith(a.error, "the site asked for a pause")
		           ? "the instance asked for a pause, and there is no time to wait for its end"
		           : "no answer in time";
	default:
		return a.error;
	}
}

Wire::Wire() : pool(PoolLimits()) {
}

Wire &Wire::Get() {
	static std::atomic<Wire *> wire {nullptr};
	static std::once_flag once;
	std::call_once(once, [] {
		wire = new Wire();
#ifndef _WIN32
		pthread_atfork(nullptr, nullptr, [] { wire = new Wire(); });
#endif
	});
	return *wire.load();
}

shared_ptr<http::SharedGovernor> Wire::GovernorOf(const string &base) {
	std::lock_guard<std::mutex> guard(lock);
	auto &slot = governors[base];
	if (!slot) {
		slot = make_shared_ptr<http::SharedGovernor>();
	}
	return slot;
}

std::shared_ptr<http::Transport> Wire::TransportOf(const http::TransportConfig &config) {
	string key;
	auto add = [&](const string &part) { key += std::to_string(part.size()) + ":" + part; };
	for (auto &part : {config.ca_pem, config.client_cert_pem, config.client_key_pem, config.proxy_host, std::to_string(config.proxy_port),
	                   config.proxy_user, config.proxy_password}) {
		add(part);
	}
	for (auto &entry : config.no_proxy) {
		add(entry);
	}
	key = Sha256Hex(key); // the cache outlives secrets
	const auto now = std::chrono::steady_clock::now();
	std::lock_guard<std::mutex> guard(lock);
	auto oldest = transports.end();
	for (auto it = transports.begin(); it != transports.end();) {
		if (now - it->second.made > kTransportAge) {
			it = transports.erase(it);
			continue;
		}
		if (oldest == transports.end() || it->second.made < oldest->second.made) {
			oldest = it;
		}
		++it;
	}
	auto found = transports.find(key);
	if (found != transports.end()) {
		return found->second.transport;
	}
	auto transport = std::make_shared<http::HttplibTransport>(config);
	if (transports.size() >= kMaxTransports) {
		transports.erase(oldest);
	}
	transports[key] = {transport, now};
	return transport;
}

std::shared_ptr<http::Transport> OpenTransport(ClientContext &context, const InstanceUrl &instance, const string &ca_file,
                                               const string &client_cert_path, const string &client_key_path) {
	http::TransportConfig config;
	config.connect_timeout = std::chrono::seconds(30);
	config.read_timeout = std::chrono::seconds(300);
	config.user_agent = SnClient::UserAgent();
	if (!client_cert_path.empty()) { // through DuckDB's file system: its access rules apply
		config.client_cert_pem = ReadCredentialFile(context, "CLIENT_CERT_PATH", client_cert_path);
		config.client_key_pem = ReadCredentialFile(context, "CLIENT_KEY_PATH", client_key_path);
	}
	if (!instance.secure) {
		config.client_cert_pem.clear();
		config.client_key_pem.clear();
		return Wire::Get().TransportOf(config);
	}
	const auto ca = ca_file.empty() ? EnvOr("SSL_CERT_FILE") : ca_file;
	if (!ca.empty()) {
		config.ca_pem = ReadCaFile(ca);
	}
	auto value = EnvOr("HTTPS_PROXY");
	if (value.empty()) {
		value = EnvOr("https_proxy");
	}
	ProxyConfig proxy;
	try {
		proxy = ParseProxy(value);
	} catch (std::invalid_argument &e) {
		throw InvalidInputException(string(e.what()));
	}
	config.proxy_host = proxy.host;
	config.proxy_port = proxy.port;
	config.proxy_user = proxy.user;
	config.proxy_password = proxy.password;
	if (!proxy.host.empty()) {
		config.no_proxy = StringUtil::Split(EnvOr("NO_PROXY") + "," + EnvOr("no_proxy"), ',');
	}
	return Wire::Get().TransportOf(config);
}

string TrustText(const string &method, const string &target) {
	return Failed(method, target, 1, "SSL certificate loading failed") + kTlsAdvice;
}

string TransportText(const string &method, const string &target, const http::Attempt &a, int attempts, bool secure) {
	auto text = Failed(method, target, attempts, TransportReason(a));
	if (a.failure == http::Failure::TLS) {
		return text + kTlsAdvice;
	}
	text += "Check that the instance is up and reachable from this machine; behind a proxy, set HTTPS_PROXY before starting DuckDB";
	if (method == "GET") {
		text += "; servicenow_max_retries sets how often a read is retried";
	}
	// TLS 1.3 refuses a missing client certificate only after the handshake, which looks like a connection that broke
	const bool connected = a.failure != http::Failure::RESOLVE && a.failure != http::Failure::CONNECT && a.failure != http::Failure::DEADLINE;
	if (secure && connected) {
		text += ". If the instance requires a client certificate (mTLS), give the secret CLIENT_CERT_PATH and CLIENT_KEY_PATH";
	}
	return text;
}

} // namespace servicenow
} // namespace duckdb
