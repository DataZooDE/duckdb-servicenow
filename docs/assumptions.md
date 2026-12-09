# API assumptions A-1 … A-28: what has been verified

The extension relies on a number of ServiceNow API behaviors. Each one has an ID (A-1 … A-28) and, where possible, a
contract test. The tests are in `mock/contract/` (`make mock_contract`, `make pdi_contract`) and run against the mock and
against a real instance.

**Verified against a ServiceNow developer instance** (a service account such as `svc_duckdb` without admin rights, time
zone Europe/Berlin): the contract tests, the SQL suite and the user stories pass. Where several answers were possible, what
the instance does is recorded in `mock/contract/observed/pdi.json`; the mock is compared with it on every run.

**What the instance disproved or refined**

| Finding | Consequence |
|---|---|
| With `sysparm_no_count=true` there is no `Link` header; `X-Total-Count` is the page's rows before ACLs hid some (857 visible of 1000). | The scan ended on a page whose rows were all hidden. It now steps over it by the raw count. |
| `sys_choice` has rows for free-text fields too (suggestions, e.g. `short_description`). The dictionary's `choice` attribute (1 and 3 dropdown, 2 suggestions) decides. | `short_description` was a struct. Types come from the dictionary alone now; `sys_choice` is not read. |
| `=`, `IN`, `LIKE` ignore accents as well as case. | No change: DuckDB checks them again. The mock does the same now. |
| `IN` drops a leading space of an item; `=` and `LIKE` do not. | Only such `IN` lists stay in DuckDB; edge spaces and backslashes are sent otherwise. |
| A value starting with `javascript:` is evaluated. | Confirms that it is never sent. |
| URLs of 8 KB are accepted, 16 KB are not. `sysparm_limit` 20000 is. | Confirms the URL budget. |
| Password logins to the API can be limited to users with `snc_basic_auth_api_access` or "Machine" users; others get a plain 401. | Documented in the README. |
| `^^` in a query is a `^` in a value; there is no other escaping. | Values with `^` could be sent; not built, DuckDB filters them. |
| A condition with an unknown field **or operator** is ignored. Spaces and line breaks around names are fine. | Raw queries are checked before they are sent. |
| A condition on a field the user may not read is a 403 for the whole query. | The error names the conditions; optional conditions are dropped. |
| What the Aggregate API does | `docs/design/aggregates-topn.md` |

| ID | What the extension relies on | Contract test | Mock | Measured on a developer instance |
|---|---|---|---|---|
| A-1 | Table API parameters, display modes, error envelopes, URL up to 8 KB | `test_fields_limit…`, `test_display_value_modes…`, `test_accepted_url_length` | pass | pass |
| A-2, A-14 | Aggregate API, AVG precision | `test_aggregates_and_group_by`, `test_average_precision`, `test_aggregate_assumptions.py` | pass | pass |
| A-3 | Batch API is not transactional | `test_batch_is_not_transactional` | pass | pass |
| A-4 | Metadata tables readable | `test_metadata_tables` | pass | pass |
| A-5 | `^OR` binds tighter than `^` | `test_or_binds_tighter_than_and` | pass | pass |
| A-6 | Date-times are UTC on the wire **and in query literals** | `test_date_time_*` (needs a non-UTC test user) | pass | pass |
| A-7, A-8 | Currency and duration formats | `test_currency_wire_format`, `test_duration_wire_format` | pass | pass |
| A-9 | String operators return a superset (case) | `test_string_operators…`, `test_umlauts…` | pass | pass |
| A-10 | Empty values in ISEMPTY, `!=`, booleans, integers | `test_isempty…`, `test_not_equal…`, `test_boolean…` | pass | pass |
| A-11 | No escaping; `NULL` and `javascript:` literals | `test_a_comma_*`, `test_literals_the_instance_interprets` | pass | pass |
| A-12 | Keyset paging; `rel="next"` without a count | `test_keyset_paging…`, `test_link_header…` | pass | pass |
| A-15, A-16, A-19, A-20 | Writes: no If-Match, client `sys_id`, journals, delete audit | `test_no_conditional_patch` … | pass | pass; the delete audit is not readable without a read role (see A-28) |
| A-24 | A write the instance does not store is answered 2xx (the echo shows what is stored); DELETE of a missing record is 404; a batch answer names every sub-request once | `test_write_outcomes.py` | pass | pass |
| A-21, A-23 | OAuth client credentials, 429 with Retry-After | mock only | pass | cannot be provoked |
| A-17 | Import Set API transforms at once and answers per transform map (`status`, target `sys_id`); coalesce updates; the Batch API accepts it | `test_governed_routes.py` | pass | pass (with a staging table `u_imp_duckdb_incident` set up for the tests) |
| A-18 | IRE answers per item (`operation`, `sysId`, `errors` only when there are some); missing identifiers: `MISSING_MATCHING_ATTRIBUTES` + `ABANDONED`; a given `sys_id` updates exactly that CI; the Batch API accepts it | `test_governed_routes.py` | pass | pass |
| A-13 | Quotas | listed as skipped | – | cannot be verified on a developer instance |
| A-22 | JWT bearer: RS256 assertion, `iss` = `aud` = client id, `sub` = `user_name`, `kid` in a verifier map; the grant needs the client secret too | `auth_jwt.test` (mock and instance) | pass | pass: without the secret `access_denied`; an unknown user or key id is refused; without a key id, the map's only certificate is used |
| A-25 | Authorization code with PKCE for a public client (no secret); `sys_id=javascript:gs.getUserID()` names the user of a token | `auth_code.test`, by hand on the instance | pass | pass (consent given once in a browser) |
| A-26 | A currency value is written as `amount` (the instance's currency) or `CODE;amount`; read back converted to the reference currency without a code; anything else is stored as 0 without an error | `test_currency_write.py`, `test/sql/pdi/write_currency.test`, `write_currency.test` | pass | pass (with the role `asset`) |
| A-27 | A refresh does not replace the refresh token | by hand: the stored secret is unchanged after a refresh in a new process | rotates (worst case) | pass: no rotation |
| A-28 | With a read role, `sys_audit_delete` is fully visible to the test user | `integrator_governed.test` (`deletes_by = 'audit'`) | pass | pass (972 of 972 rows) |
| A-29 | `sys_audit` ignores the row and field ACLs of the audited table; an update writes one row per changed field (text values, `JOURNAL FIELD ADDITION` as a journal's old value, `DELETED` with checkpoint -1 for a delete); inserts are not audited; a condition on an unreadable field answers 403, also in an OR | `history.test` (mock and instance) | pass | pass: 7 audited knowledge articles the user cannot read; `user_password` probe 403 |
| A-30 | The Attachment API applies the rights of a file's record, the Table API on `sys_attachment` does not; `/attachment/<id>/file` answers `Accept: */*` with the bytes | `attachments.test` (mock and instance) | pass | pass: 3,084 records in the table, none through the API; a JSON file read back byte-equal |
| A-31 | Creating a knowledge article needs the right to contribute to its knowledge base | `test/sql/pdi/knowledge.test` | n/a | pass: refused by a business rule on one base, allowed on the other |
