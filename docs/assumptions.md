# HLD assumptions A-1 … A-23: what has been verified

Executable in `mock/contract/` (`make mock_contract`, `make pdi_contract`).

**State on 2026-12-04: no assumption has been verified against a real instance.** The suite passes
against our own mock, which encodes the same assumptions, so that only proves the suite runs. The PDI run
waits for credentials in `.env`.

| ID | What the extension relies on | Contract test | Mock | PDI |
|---|---|---|---|---|
| A-1 | Table API parameters, display modes, error envelopes, URL up to 8 KB | `test_fields_limit…`, `test_display_value_modes…`, `test_accepted_url_length` | pass | **open** |
| A-2, A-14 | Aggregate API, AVG precision | `test_aggregates_and_group_by`, `test_average_precision` | pass | **open** |
| A-3 | Batch API is not transactional | `test_batch_is_not_transactional` | pass | **open** |
| A-4 | Metadata tables readable | `test_metadata_tables` | pass | **open** |
| A-5 | `^OR` binds tighter than `^` | `test_or_binds_tighter_than_and` | pass | **open** |
| A-6 | Date-times are UTC on the wire **and in query literals** | `test_date_time_*` (needs a non-UTC test user) | pass | **open** |
| A-7, A-8 | Currency and duration formats | `test_currency_wire_format`, `test_duration_wire_format` | pass | **open** |
| A-9 | String operators return a superset (case) | `test_string_operators…`, `test_umlauts…` | pass | **open** |
| A-10 | Empty values in ISEMPTY, `!=`, booleans, integers | `test_isempty…`, `test_not_equal…`, `test_boolean…` | pass | **open** |
| A-11 | No escaping; `NULL` and `javascript:` literals | `test_a_comma_*`, `test_literals_the_instance_interprets` | pass | **open** |
| A-12 | Keyset paging; `rel="next"` without a count | `test_keyset_paging…`, `test_link_header…` | pass | **open** |
| A-15, A-16, A-19, A-20 | Writes: no If-Match, client `sys_id`, journals, delete audit | `test_no_conditional_patch` … | pass | **open** |
| A-21, A-23 | OAuth client credentials, 429 with Retry-After | mock only | pass | not provokable |
| A-13, A-17, A-18, A-22 | Quotas, import sets, IRE, JWT bearer | listed as skipped | – | not verifiable here |
