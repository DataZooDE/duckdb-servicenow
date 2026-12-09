# Setting up ServiceNow for DuckDB

For the ServiceNow administrator who prepares the user and, if needed, the OAuth application that DuckDB logs in with.
The [README](../README.md#-connect) shows the DuckDB side.

## The user

Create a **dedicated user** (here `svc_duckdb`), never an administrator. Give it only the rights of the tasks below. If people
sign in as themselves (`oauth_authorization_code`), their own rights apply instead, and this page tells you which rights
the tasks need.

Everything DuckDB reads or writes is limited by the user's rights. ServiceNow hides records and fields the user may not
read without an error, so a missing right shows up as missing rows or empty columns, not as a message.

| Task | What the user needs |
|---|---|
| Any use | On recent releases the role `snc_platform_rest_api_access` (Table API). For a password login of a user that is not a "Machine" user also `snc_basic_auth_api_access`; without it a correct password gets a 401. (Both from ServiceNow's documentation; the developer instance's user had them.) |
| Read tables | Read access to the tables, and to `sys_db_object` and `sys_dictionary`, where the column types come from. |
| `servicenow_choices` | Read access to `sys_choice`. |
| `.display` filters on references to a table that extends another (`cmdb_ci`, `incident`) | Read access to `display_override` in `sys_dictionary_override`; without it, DuckDB filters those rows itself (slower, same result). |
| `servicenow_aggregate`, `servicenow_aggregate_pushdown` | The right to aggregate the table; otherwise the instance answers "Insufficient rights to aggregate records". It also counts records that row-level rules hide from the user. |
| `INSERT`, `UPDATE`, `DELETE` | Create, write and delete access to the tables and fields. A field the user may not write is ignored by ServiceNow without an error; `servicenow_last_commit()` reports it as `different` where the stored value can be compared, otherwise as `unverifiable`. Writes also read: the written tables (to check what was stored), the referenced tables where a value is given by name (`{'display': ...}`), and for IRE `sys_choice`. |
| `servicenow_history` | Read access to `sys_audit` (for example the role `audit_viewer`), to the table, and to `sys_choice` and the referenced tables for display values. **`sys_audit` has rights of its own:** whoever may read it sees the old and new values of every audited record and field, also those the table's ACLs hide. `servicenow_history` filters them; a direct query on `sys_audit` or `sys_journal_field` does not. The filter protects against showing too much by accident, not against a person who writes their own SQL with the same login: give the right to people who may see all records, or to a service user whose queries you control (a report, a pipeline). `changed_by` names users that may be hidden otherwise. |
| `servicenow_attachment_content` | Read access to the record a file belongs to (the Attachment API checks it). The table `sys_attachment` may list files of records the user cannot read; their content stays protected. |
| Catalog request variables | Read access to `sc_item_option_mtom`, `sc_item_option` and `item_option_new`; many instances show their rows only to the requester and fulfillers (the developer instance showed none to a user without `itil`). |
| Knowledge articles | Reading follows the knowledge bases' user criteria; creating an article needs the right to contribute to its knowledge base (otherwise the business rule "Check User CanContribute To Kb" refuses it). |
| `servicenow_sync` (mirror) | Read access to the table. For cheap deletes also read access to `sys_audit_delete` (for example a role with one read ACL on it); without it, every run compares all `sys_id`s. |
| Import sets (`WRITE_ROUTES ... 'import_set'`) | The roles `import_set_loader` and `import_transformer`, and the staging table with its transform map. |
| IRE (`WRITE_ROUTES ... 'ire'`) | A CMDB role that may write the CI classes, and the data source as a choice of `cmdb_ci.discovery_source`. |

A mirror holds what its user may see, and ServiceNow's access rules do not come with it: whoever can read the mirror's
database sees all of it. Mirror with a user whose rights match the people who will read the mirror.

## OAuth applications

Register them under *System OAuth > Application Registry*. Give DuckDB users the client id; a client secret, where there is
one, belongs in an environment variable, not in a script.

**Client credentials** (`PROVIDER oauth_client_credentials`): an OAuth application for the client credentials grant. Some
releases switch that grant on with a system property; if `/oauth_token.do` answers `unsupported_grant_type`, check it.
Whose rights its tokens carry is configured in the application; check that in ServiceNow's documentation for your release (not
measured here). A mirror records the client id as its user.

**Sign-in as yourself** (`PROVIDER oauth_authorization_code`):

1. A public client (no client secret needed), with the redirect URL `http://localhost:65000/`, exactly, with the slash. Another
   loopback address works if every user sets the same one as `REDIRECT_URI`: `http://localhost:<port>/<path>` or
   `http://127.0.0.1:<port>/<path>`, with an explicit port and no query. DuckDB listens there for the browser's redirect.
2. PKCE is always used (S256).
3. The refresh token lifespan of the application decides how often users sign in again. DuckDB stores the refresh token in
   the user's DuckDB secret, unencrypted if the secret is persistent.

**JWT** (`PROVIDER oauth_jwt_bearer`), for a service with its own key:

1. Upload the service's X.509 certificate (*System Definition > Certificates*).
2. Create a JWT verifier map with that certificate. Its key id is what DuckDB sends as `JWT_KEY_ID`; with one certificate in
   the map, a login without a key id works too (measured: `test/sql/pdi/auth_jwt.test`).
3. Create an OAuth application of the JWT bearer type with that verifier map. The user field is `user_name`: DuckDB sends the
   user's `user_name` as `JWT_SUBJECT`.
4. The JWT grant needs the application's client secret as well (measured: without it the answer is `access_denied`).

**Client certificates (mTLS):** set up an inbound mutual authentication profile as ServiceNow describes it. DuckDB presents the
certificate on every connection, the token endpoint included. This is tested against the mock only, not on an instance.

## What DuckDB sends where

- ServiceNow requests go only to the `INSTANCE` of the secret, over HTTPS (plain `http` is refused), through `HTTPS_PROXY` if
  it is set.
- Table reads use the Table API (`/api/now/table`); writes the Batch API (`/api/now/v1/batch`), and the Import Set and IRE APIs
  where `WRITE_ROUTES` says so; `servicenow_aggregate` the Aggregate API. For a browser sign-in, the user's browser opens
  `/oauth_auth.do` and DuckDB calls `/oauth_token.do`. `servicenow_request` reaches any path under `/api/` that its user may
  call.
- Apart from the instance, one telemetry request goes to DataZoo's PostHog project (`https://eu.i.posthog.com`) when the
  extension loads, unless `DATAZOO_DISABLE_TELEMETRY=1`. It holds no ServiceNow data; the
  [README](../README.md#-telemetry) lists what it holds.
- Two requests at a time by default (`servicenow_max_streams`), fewer when the instance throttles. Other integrations share the
  same capacity: agree on a higher number with the people who run the instance.
