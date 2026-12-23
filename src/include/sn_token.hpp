#pragma once
// The logins of this process: how each PROVIDER gets its tokens, and where a rotated refresh token goes (docs/design/logins.md).
#include "sn_http.hpp"

#include "datazoo/http/redactor.hpp"
#include "datazoo/oauth2/grants.hpp"

namespace duckdb {
namespace servicenow {

namespace oauth2 = datazoo::oauth2;

//! Tokens, codes, assertions and client secrets of this process, removed from any text.
http::Redactor &LiveSecrets();

//! The instance as an OAuth provider, and the secret as its client.
oauth2::Provider ProviderOf(const string &instance_base);
oauth2::Client ClientOf(const Credentials &creds);

//! A header value that never changes: a password, or a token that belongs to no secret yet.
class FixedLogin : public http::Authenticator {
public:
	FixedLogin(http::Origin origin_p, string value_p) : origin(std::move(origin_p)), value(std::move(value_p)) {
	}
	const http::Origin &For() const override {
		return origin;
	}
	std::string Authorization(const std::string &, const http::Canceller &) override {
		return value;
	}
	std::string Identity() const override;

private:
	http::Origin origin;
	string value;
};

//! After servicenow_login: the tokens of the new login, so every client of this process uses them at once.
void SeedLogin(const Credentials &creds, const oauth2::TokenAnswer &tokens);

} // namespace servicenow
} // namespace duckdb
