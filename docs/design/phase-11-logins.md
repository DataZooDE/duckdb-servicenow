# Phase 11: logins (authorization code, JWT bearer, mTLS) and the open small items

Status: revised after the design review (crew review 16: request changes, 17 findings, all taken; see `docs/decisions.md`).
HLD §5.1 and §12, BRD acceptance (production instances that allow neither basic auth nor a shared client secret).

**Decided by the user (2026-12-05):** logins first; the OAuth/JWT test configuration may be created on the developer instance; the one
interactive login and consent click on the developer instance may be done in the user's Chrome; DuckLake test; a read role for
`sys_audit_delete`; currency writes after a contract test; `reconcile_every` (done: default 7 days, NULL never, negative refused).

## 0. Measure first (contract tests on the developer instance, before the code that depends on them)

| Question | Decides |
|---|---|
| Does the `refresh_token` grant return a new refresh token, and is the old one then dead? | how much write-back is needed (§2.3) |
| Does an outer 401 on `/api/now/v1/batch` run no sub-request? | the batch resend after a 401 (§2.4) |
| Which `iss`/`aud`/`sub` does the JWT verifier map accept; is `jti` enforced; how far may `iat`/`exp` lie? | the assertion (§1.2) |
| Does a public client (no secret) with PKCE get tokens? Does the JWT grant need the client secret? | the secretless path (§1.4) |
| How does the extension learn who it is logged in as (user name and `sys_id`)? | the principal of a mirror (§2.5) |
| Does inbound mTLS use the instance's normal host and port? | mTLS on the instance, or mock only |

## 1. Providers

### 1.1 `oauth_authorization_code`

```sql
CREATE PERSISTENT SECRET sn_me (TYPE servicenow, PROVIDER oauth_authorization_code,
  INSTANCE 'acme.service-now.com', CLIENT_ID '...');               -- a public client: no secret needed
CALL servicenow_login('sn_me');
-- secret | instance | user | persisted | expires
-- sn_me  | https://acme.service-now.com | beth.anglin | true | 2027-01-04 ...
```

- `servicenow_login(secret, open_browser := true, redirect_url := NULL)` runs `/oauth_auth.do` with PKCE (S256 only) and a random
  128-bit `state`. The redirect URI is the secret's `REDIRECT_URI` (default `http://localhost:65000/`), sent exactly as written; the
  listener binds the loopback address and port it names **before** the URL is shown, fails at once if the port is busy (naming the URI
  to register; never another port), accepts exactly one callback whose `state` matches in constant time (the library's
  `OAuth2CallbackHandler`), shows a static page that echoes nothing, and waits at most 5 minutes, checking Ctrl-C.
- PKCE, `state` and the authorization URL come from `datazoo-oauth2`; the listener lives in the extension (the library's waits 60 s
  and cannot be interrupted; an interruptible wait upstream is a later library change).
- **Without a browser:** `open_browser := false` prints and returns the URL (`url` column) and still waits; in a second step,
  `servicenow_login('sn_me', redirect_url := '<the address the browser ended on>')` takes the code from a pasted redirect (state checked
  against the pending login of this process). Tests set `servicenow_login_browser_command` (a setting, empty by default; run with the URL
  as its only argument, never through a shell) to a script that follows the redirect.
- The code is exchanged at `/oauth_token.do` **once** (never retried; §2.4).

### 1.2 `oauth_jwt_bearer`

```sql
CREATE SECRET sn_jwt (TYPE servicenow, PROVIDER oauth_jwt_bearer, INSTANCE 'acme.service-now.com',
  CLIENT_ID '...', CLIENT_SECRET '...', JWT_SUBJECT 'svc.duckdb', JWT_KEY_ID 'duckdb-1', PRIVATE_KEY_PATH '/run/keys/sn.pem');
```

- Assertion: header `{"alg":"RS256","typ":"JWT","kid":JWT_KEY_ID}`; claims `iss` = `aud` = client id (no other audience is tried),
  `sub` = `JWT_SUBJECT`, `iat` = now − 30 s, `exp` = now + 5 min (or the instance's limit, measured), `jti` = 128 random bits, a **new
  assertion for every request**, never reused. No `nbf`.
- The key file is read through DuckDB's `FileSystem` (so `enable_external_access` and allowed paths apply), must be an absolute path,
  is checked at `CREATE SECRET` (readable, an RSA private key, not encrypted: an encrypted key is refused with "decrypt it with
  `openssl pkey`"), and is never kept in the secret or a message.

### 1.3 mTLS, with any provider

`CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` (absolute, read through `FileSystem`, parsed into `X509`/`EVP_PKEY`, checked to match at
`CREATE SECRET`) are presented on **every** connection to the instance, the token endpoint included; the connection pool key
includes the certificate's fingerprint. A handshake the server refuses because of the client certificate gets its own advice
("the instance refused the client certificate CLIENT_CERT_PATH ..."), not the CA advice.

### 1.4 Options per provider

| Option | basic | client_credentials | authorization_code | jwt_bearer |
|---|---|---|---|---|
| `USERNAME`, `PASSWORD` | required | – | – | – |
| `CLIENT_ID` | – | required | required | required |
| `CLIENT_SECRET` | – | required | optional (public client) | as A-22 shows |
| `OAUTH_SCOPE` | – | optional | optional | optional |
| `REDIRECT_URI` | – | – | optional | – |
| `JWT_SUBJECT`, `JWT_KEY_ID`, `PRIVATE_KEY_PATH` | – | – | – | required |
| `CLIENT_CERT_PATH`, `CLIENT_KEY_PATH` | optional | optional | optional | optional |

An option that does not belong to the provider is an error naming the provider. `redact_keys` lists every secret value
(`password`, `client_secret`, `refresh_token`, `login_id`).

## 2. Tokens

### 2.1 Token state, outside the attach

ATTACH copies the credentials once (`sn_catalog.cpp`, `config.creds`); scans, writes and sync use that copy. So **tokens never live
in `Credentials`**. A process-wide `TokenState` per **login identity** holds the access token, its expiry and (authorization code)
the refresh token, under its own mutex; every client asks it for a header.

- Identity = SHA-256 over length-prefixed fields: provider, instance, client id, and
  - client credentials: the client secret's SHA-256 (replacing today's `std::hash`);
  - authorization code: the secret's `login_id`, a random non-secret value `servicenow_login` writes, kept across rotations;
  - JWT: subject, key id, the key's SHA-256 fingerprint;
  - with mTLS also the certificate's fingerprint.
  Two secrets for two users of one OAuth app therefore never share a token.
- The secret seeds the state on first use (the refresh token as stored). Refreshes are serialized per identity, a minute before expiry.
- Bounded (expired entries dropped, at most 256 identities); `DROP SECRET` or replacing it starts a new generation.

### 2.2 Who refreshes when

| Event | What happens |
|---|---|
| access token expires within a minute | one refresh per identity; other threads wait for it |
| a GET gets 401 | refresh once, forced with the rejected token (a token another thread already renewed is used instead), resend once |
| refresh answered `invalid_grant` | re-read the persisted secret once (another process may have rotated it); else "Run CALL servicenow_login('sn_me')" |
| refresh answer lost | never resent (a rotated token may be dead); re-read the secret once, else the login advice |

### 2.3 Writing the refresh token back

- `servicenow_login` writes the secret synchronously through the secret manager (`CREATE OR REPLACE` with the **same storage and
  scope**: a temporary secret stays in memory, a persistent one on disk) and reports `persisted` only after the write succeeded.
- A rotation during a query goes into `TokenState`; it is persisted best-effort after the statement (never from a scan thread, never
  failing the query), with one warning if that fails. If the refresh answer has no new refresh token, the old one stays.
- Several processes on one persistent secret: the second one re-reads on `invalid_grant` (§2.2). Documented: "one process refreshing
  a persistent secret at a time"; no lock file.
- `duckdb_secrets()` shows `refresh_token`, `login_id` and `client_secret` redacted (tested).
- The README says DuckDB stores persistent secrets **unencrypted** in `~/.duckdb/stored_secrets` and recommends a temporary secret
  plus `servicenow_login` per session where that matters.

### 2.4 Which requests may be repeated

`Exchange` gets an explicit `Repeat {SAFE, NEVER}` instead of guessing from the path: `NEVER` for the `authorization_code` and
`refresh_token` grants; JWT retries sign a new assertion; client credentials stay `SAFE`. One rule `RetryAfter401(method, target)`:
only OAuth providers, only GET and the **outer** batch POST (if §0 shows an outer 401 runs nothing), with the forced refresh; a 401 inside
a batch answer is never resent.

### 2.5 Who is logged in

`CredentialsOf` gives a mirror its principal: basic = user name; client credentials = client id; JWT = subject; authorization code =
the user name the instance reports (measured how, §0), else the `login_id`. A mirror run under another principal is refused ("... mirrors
incident as beth.anglin, not as abel.tuter; use another target"), so a mirror never mixes two users' visibility.

## 3. Errors (per provider and stage; the secret name quoted as an SQL literal)

| Stage | Text |
|---|---|
| no refresh token yet | `secret 'sn_me' has no login yet: CALL servicenow_login('sn_me')` |
| refresh refused | `the login of secret 'sn_me' expired or was revoked: CALL servicenow_login('sn_me')` (temporary secret: "... again in this session") |
| consent denied / OAuth error | the allowlisted OAuth `error` code and the instance's description, never the request |
| port busy | `cannot listen on http://localhost:65000/ ... set REDIRECT_URI to another registered redirect` |
| JWT refused | names `JWT_KEY_ID`, the JWT verifier map, the certificate and that `JWT_SUBJECT` must match a user's `user_name` |
| client certificate refused | names `CLIENT_CERT_PATH` and the instance's mTLS profile |

Redaction: a process-wide, bounded registry of live secret strings (tokens, codes, verifiers, assertions, client secrets) in raw,
URL-encoded and JSON-escaped forms; raw token answers, callback queries and request forms never enter an error.

## 4. Mock

`/oauth_auth.do` (approves at once; checks PKCE S256, the exact redirect URI, `state` passed back), the `authorization_code`,
`refresh_token` (rotating; the old token dead; faults: drop the connection after rotating) and `jwt-bearer` grants (RS256 checked against
a configured certificate; `iss`, `sub`, `aud`, `exp`, `jti` reuse), outer-batch 401, and a TLS listener that requires a client
certificate.

## 5. Tests

- Catch2: claims, base64url and signing of the assertion; identity keys (two users of one app differ; rotation keeps the key); the redaction
  registry with `+ / =` tokens.
- Mock SQL and e2e: login through the browser-command hook; pasted redirect; wrong or missing `state`, wrong redirect, busy port, Ctrl-C,
  denied consent; refresh and rotation persisted, then used by a **second process** without login, and by **two processes at once**; a
  lost refresh answer; outer 401 → one resend, sub-request 401 → none; JWT good, wrong key, expired, `jti` reuse; mTLS required and
  missing, wrong key for the certificate; `duckdb_secrets()` redacted; file access refused under `enable_external_access = false`.
- ThreadSanitizer: refreshes from several streams.
- Developer instance: §0, then JWT end to end and the authorization code once (consent in the user's Chrome), and a second process that
  only refreshes.

## 6. Objects on the developer instance (approved by the user)

- OAuth application `DuckDB test` (public client, redirect `http://localhost:65000/`, PKCE).
- For JWT: the public test certificate (generated here; the private key stays beside `.env`, gitignored), a JWT verifier map, an OAuth
  application `DuckDB JWT test` (JWT bearer). If the grant needs a client secret, the user copies it into `.env` (no secret passes
  through a command line or a page I type into).
- Not without asking: the system property for client credentials (out of the box) and anything for inbound mTLS.

## 7. Small items

- `reconcile_every`: done (default 7 days; NULL turns off only the scheduled comparison, `deletes := 'reconcile'` still compares, an
  unreadable audit still falls back; 0 compares every run; negative refused).
- DuckLake: done. `scripts/stock_ducklake.sh` (stock CLI, run by `smoke_loadable.sh`): two snapshots per run (the claim, then all
  changes), the state tables inside the lake, a failed run leaves the mirror unchanged. Not a sqllogictest: the officially built
  ducklake binary crashes in DuckDB's test runner (its own build of DuckDB), not in the stock CLI or the Python client.
- `sys_audit_delete`: role `duckdb_audit_reader` with one read ACL, granted to `svc_duckdb`; the audit path is then also tested on the
  instance.
- Currency: a contract test on tagged `alm_asset` records finds the format the Table API takes; then `{'amount': x, 'currency': 'EUR'}`.
