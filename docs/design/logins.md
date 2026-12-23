# Logins: authorization code, JWT bearer, mTLS

Many production instances allow neither basic authentication nor a shared client secret. For them, the extension supports
two more OAuth providers: `oauth_authorization_code`, where a person logs in once in a browser with PKCE, and
`oauth_jwt_bearer`, where a service signs a JWT with its own key. A client certificate (mTLS) can be added to any provider.
Tokens live in a process-wide state per login identity, outside the attached catalogs, and a refresh token is written back
to the DuckDB secret.

## 0. Measured on a developer instance

These questions were answered by contract tests or by hand before the code that depends on them was written.

| Question | Answer | Consequence |
|---|---|---|
| Does the `refresh_token` grant return a new refresh token, and is the old one then dead? | No rotation: the stored secret is unchanged after a refresh in a new process (A-27). | The write-back (§2.3) handles rotation anyway, because other instances may rotate; the mock rotates (worst case). |
| Does an outer 401 on `/api/now/v1/batch` run no sub-request? | Not measured. | A 401 on a batch call is "nothing ran, not resent" (`writes.md` §5.2). Only reads are repeated after a 401. |
| Which `iss`/`aud`/`sub` does the JWT verifier map accept; is `jti` enforced? | `iss` = `aud` = client id, `sub` = the user's `user_name`, `kid` in a JWT verifier map; `jti` is checked. An unknown user or key id is refused (A-22). | The assertion (§1.2). |
| Does a public client (no secret) with PKCE get tokens? Does the JWT grant need the client secret? | PKCE without a secret works (A-25). The JWT grant needs the application's client secret; without it the answer is `access_denied` (A-22). | `CLIENT_SECRET` is optional for `oauth_authorization_code` and required for `oauth_jwt_bearer` (§1.4). |
| How does the extension learn who it is logged in as? | `sys_id=javascript:gs.getUserID()` on `sys_user` names the user of a token (A-25). | The principal of a mirror (§2.5). |
| Does inbound mTLS use the instance's normal host and port? | Not measured. | mTLS is tested against the mock only. |

## 1. Providers

### 1.1 `oauth_authorization_code`

```sql
CREATE PERSISTENT SECRET sn_me (TYPE servicenow, PROVIDER oauth_authorization_code,
  INSTANCE 'acme.service-now.com', CLIENT_ID '...');               -- a public client: no secret needed
CALL servicenow_login('sn_me');
-- secret | instance                     | user        | persisted | stored_in  | url
-- sn_me  | https://acme.service-now.com | beth.anglin | true      | local_file | NULL
```

- `servicenow_login(secret, open_browser := true, redirect_url := NULL)` runs `/oauth_auth.do` with PKCE (S256 only) and a
  random 128-bit `state`. The redirect URI is the secret's `REDIRECT_URI` (default `http://localhost:65000/`), sent exactly
  as written.
- The listener binds the loopback address and port that the redirect URI names **before** the URL is shown. It fails at
  once if the port is busy (naming the URI to register; never another port). `localhost` is two addresses: the listener
  needs `127.0.0.1` and takes `::1` as well, and a program that listens on either one makes the port "in use". Otherwise a
  browser that resolves `localhost` to the other address would hand that program the authorization code. The socket uses
  `SO_REUSEADDR` only (`SO_EXCLUSIVEADDRUSE` on Windows), never `SO_REUSEPORT`, so no other program can share the port.
- The listener accepts exactly one callback whose `state` matches in constant time, shows a static page that echoes
  nothing, and waits at most `servicenow_login_timeout` seconds (default 300), checking Ctrl-C.
- PKCE, `state`, the authorization URL and the listener come from `datazoo-oauth2`. The listener has no thread, also checks
  the `Host` header, and answers a request that is not the redirect with 400, 404 or 405.
- **Without a browser:** `open_browser := false` returns the URL (`url` column) at once and records a pending login in this
  process; it opens no browser and no listener. In a second step, within `servicenow_login_timeout` seconds and in the same
  process, `servicenow_login('sn_me', redirect_url := '<the address the browser ended on>')` takes the code from the pasted
  redirect. The `state` is checked against the pending login of this process; a pending login expires and keeps its
  redirect URI.
- `servicenow_login_browser_command` (empty by default) names a program that opens the URL instead of the default browser.
  It starts a program, so it is an absolute path, set with `SET GLOBAL` only (`lock_configuration` covers it), and nothing
  runs when `enable_external_access` is off. It is started with `fork` and `execv`, with the URL as its only argument,
  never through a shell. Tests set it to a script that follows the redirect.
- The code is exchanged at `/oauth_token.do` **once** (never retried; §2.4).
- `servicenow_login` asks the instance which user the token belongs to and keeps the user name in the secret (§2.5).

### 1.2 `oauth_jwt_bearer`

```sql
CREATE SECRET sn_jwt (TYPE servicenow, PROVIDER oauth_jwt_bearer, INSTANCE 'acme.service-now.com',
  CLIENT_ID '...', CLIENT_SECRET '...', JWT_SUBJECT 'svc.duckdb', JWT_KEY_ID 'duckdb-1', PRIVATE_KEY_PATH '/run/keys/sn.pem');
```

- Assertion: header `{"alg":"RS256","typ":"JWT","kid":JWT_KEY_ID}` (no `kid` without `JWT_KEY_ID`: measured in
  `test/sql/pdi/auth_jwt.test`, an instance with one certificate in the verifier map accepts that); claims `iss` = `aud` = client id (no other audience is
  tried), `sub` = `JWT_SUBJECT`, `iat` = now − 30 s (a local clock a little ahead of the instance's must not make the
  assertion "issued in the future"), `exp` = now + 5 min, `jti` = 128 random bits. A **new assertion for every request**,
  never reused. No `nbf`.
- The key file is read through DuckDB's `FileSystem` (so `enable_external_access` and allowed paths apply), must be an
  absolute path, and is checked at `CREATE SECRET`: readable, an RSA private key, not encrypted (an encrypted key is
  refused with "decrypt it with `openssl pkey`"). The key's SHA-256 fingerprint is stored at `CREATE SECRET`. The key
  itself is never kept in the secret or a message.

### 1.3 mTLS, with any provider

`CLIENT_CERT_PATH` and `CLIENT_KEY_PATH` (absolute, read through `FileSystem`, parsed into `X509`/`EVP_PKEY`, checked to
match at `CREATE SECRET`) are presented on **every** connection to the instance, the token endpoint included. The connection
pool key includes the certificate's fingerprint.

A handshake the server refuses because of the client certificate gets its own advice ("the instance refused the client
certificate CLIENT_CERT_PATH ..."), not the CA advice. TLS 1.3 refuses a missing client certificate after the handshake,
which reaches the client as a broken read, not a TLS error. So the advice for a failed HTTPS read also names
`CLIENT_CERT_PATH` and `CLIENT_KEY_PATH`.

The HTTP library gets the contents that were read through DuckDB's file system, not the paths.

### 1.4 Options per provider

| Option | basic | client_credentials | authorization_code | jwt_bearer |
|---|---|---|---|---|
| `USERNAME`, `PASSWORD` | required | – | – | – |
| `CLIENT_ID` | – | required | required | required |
| `CLIENT_SECRET` | – | required | optional (public client) | required |
| `OAUTH_SCOPE` | – | optional | optional | optional |
| `REDIRECT_URI` | – | – | optional | – |
| `JWT_SUBJECT`, `PRIVATE_KEY_PATH` | – | – | – | required |
| `JWT_KEY_ID` | – | – | – | optional |
| `CLIENT_CERT_PATH`, `CLIENT_KEY_PATH` | optional | optional | optional | optional |

An option that does not belong to the provider is an error naming the provider. `redact_keys` lists every secret value
(`password`, `client_secret`, `refresh_token`). `login_id` is not a secret.

## 2. Tokens

### 2.1 Token state, outside the attach

ATTACH copies the credentials once (`sn_catalog.cpp`, `config.creds`); scans, writes and sync use that copy. So **tokens
never live in `Credentials`**. The library's `TokenStore` holds, per **login identity** and for the whole process, the access
token, its expiry and (authorization code) the refresh token; `SecretGrant` (`src/ext/sn_token.cpp`) gets new ones.

- Identity = SHA-256 over length-prefixed fields, computed by one function in the pure layer: provider, instance, client id,
  and
  - client credentials: the client secret's SHA-256;
  - authorization code: the secret's `login_id`, a random non-secret value that `servicenow_login` writes, kept across
    rotations;
  - JWT: subject, key id, the key's SHA-256 fingerprint;
  - with mTLS also the certificate's fingerprint.
  Two secrets for two users of one OAuth app therefore never share a token.
- The secret seeds the state on first use (the refresh token as stored). Refreshes are serialized per identity, a minute
  before expiry.
- Bounded: at most 256 identities, the one used longest ago goes first. `DROP SECRET` or replacing a secret starts a new
  generation.
- An attached catalog reads its secret again by name only for the same login: kind, instance, client and client
  certificate must match (`CheckSameLogin`). Otherwise the error says "DETACH and ATTACH it again", so a replaced secret
  never sends its credentials to an instance attached with another one.

### 2.2 Who refreshes when

| Event | What happens |
|---|---|
| access token expires within a minute | one refresh per identity; other threads wait for it and share its failure |
| a GET gets 401 | refresh once, forced with the rejected token (a token another thread already renewed is used instead), resend once |
| refresh answered `invalid_grant` | re-read the persisted secret once (within this process); else "Run CALL servicenow_login('sn_me')" |
| refresh answered 429 | retried (it did not run) |
| refresh answered 5xx, or with a page instead of tokens | "try again later", not reported as an expired login; the next statement sends the same token again |
| refresh answer lost | never resent (a rotated token may be dead); the used refresh token is marked as spent and never sent again; a new login is asked for |

### 2.3 Writing the refresh token back

- `servicenow_login` writes the secret synchronously through the secret manager (`CREATE OR REPLACE` with the **same
  storage and scope**: a temporary secret stays in memory, a persistent one on disk) and reports `persisted` only after the
  write succeeded.
- A rotation during a query goes into the `TokenStore`. It is persisted best-effort after the statement (never from a scan
  thread, never failing the query), with one warning if that fails. If the refresh answer has no new refresh token, the old
  one stays.
- The write-back is version-dependent in DuckDB. DuckDB 2.0 runs only the client-context hooks that a statement started
  with, and a write under the finished transaction of a statement never becomes visible on 2.0, while a write under the
  system transaction conflicts on 1.5. So the hook is registered at ATTACH and in `servicenow_login`, and the write-back
  runs in a transaction of its own on an internal connection.
- A rotation is written back only while the stored secret holds the same login; only the newest per login, one at a time.
  Rotations of a closed database are dropped.
- Several processes on one persistent secret: DuckDB loads persistent secrets once per process, so re-reading the secret on
  `invalid_grant` helps only within a process. The README says to run one refreshing process per persistent secret. There
  is no lock file. On an instance that does not rotate refresh tokens (A-27), this is no limit.
- `duckdb_secrets()` shows `refresh_token` and `client_secret` redacted (tested).
- The README says that DuckDB stores persistent secrets **unencrypted** in `~/.duckdb/stored_secrets` and recommends a
  temporary secret plus `servicenow_login` per session where that matters.

### 2.4 Which requests may be repeated

Every request says whether it may be repeated (`http::Repeat`); nothing is guessed from the path. `NEVER` applies to the
grants whose content works once. `RefreshGrant` sends a refresh again only if the instance cannot have acted on it (429, or no
connection); a code is sent once. JWT retries sign a new assertion; client credentials stay `SAFE`. After a 401, only OAuth providers and only GET requests
are sent again, with the forced refresh. A write, a batch call, and a 401 inside a batch answer are never resent.

### 2.5 Who is logged in

`Principal(creds)` gives a mirror its principal: basic = user name; client credentials = client id; JWT = subject;
authorization code = the user name that `servicenow_login` read from the instance and kept in the secret. A mirror run
under another principal is refused ("... mirrors incident as beth.anglin, not as abel.tuter; use another target"), so a
mirror never mixes two users' visibility.

## 3. Errors (per provider and stage; the secret name quoted as an SQL literal)

| Stage | Text |
|---|---|
| no refresh token yet | `secret 'sn_me' has no login yet: CALL servicenow_login('sn_me')` |
| refresh refused | `the login of secret 'sn_me' expired or was revoked: CALL servicenow_login('sn_me')` (temporary secret: "... again in this session") |
| consent denied / OAuth error | the allowlisted OAuth `error` code and the instance's description (redacted), never the request |
| port busy | `cannot listen on http://localhost:65000/ ... set REDIRECT_URI to another registered redirect` |
| JWT refused | names `JWT_KEY_ID`, the JWT verifier map, the certificate and that `JWT_SUBJECT` must match a user's `user_name` |
| client certificate refused | names `CLIENT_CERT_PATH` and the instance's mTLS profile |

Redaction: a process-wide, bounded registry of live secret strings (tokens, codes, verifiers, assertions, client secrets)
in raw, URL-encoded, JSON-escaped and base64 forms. Raw token answers, callback queries and request forms never enter an error, and
no JSON is built from these strings by hand.

## 4. Mock

`/oauth_auth.do` (approves at once; checks PKCE S256, the exact redirect URI, `state` passed back); the
`authorization_code`, `refresh_token` (rotating; the old token dead; fault: drop the connection after rotating) and
`jwt-bearer` grants (RS256 checked against a configured certificate; `iss`, `sub`, `aud`, `exp`, `jti` reuse); an outer
batch 401; and a TLS listener that requires a client certificate.

## 5. Tests

- Catch2: claims, base64url (also negative cases) and signing of the assertion; identity keys (two users of one app
  differ; rotation keeps the key). Token answers, the token store, redaction and the listener are tested in the library.
- Mock SQL and end-to-end: login through the browser-command hook; pasted redirect; wrong or missing `state`, wrong
  redirect, busy port (also another program on `127.0.0.1` or `::1` only), Ctrl-C, denied consent; refresh and rotation
  persisted, then used by a **second process** without login, and by **two processes at once**; a lost refresh answer;
  JWT good, wrong key, expired, `jti` reuse; mTLS required and missing, wrong key for the certificate; `duckdb_secrets()`
  redacted; file access refused under `enable_external_access = false`.
- ThreadSanitizer (run locally): refreshes from several streams.
- Developer instance: the questions of §0, JWT end to end (`test/sql/pdi/auth_jwt.test`), the authorization code once with
  a consent given in a browser, and a second process that only refreshes.

## 6. Test setup on a developer instance

- A public OAuth application (redirect `http://localhost:65000/`, PKCE).
- For JWT: a test certificate (generated locally; the private key stays in an ignored local directory), a JWT verifier map
  (`kid` `duckdb-1`), and an OAuth application of type JWT bearer (`user_field` `user_name`, `jti` checked). Its client
  secret is read from the local test environment, never from a command line.
- Not set up: the system property for client credentials (on by default) and anything for inbound mTLS.
