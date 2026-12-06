# Aggregates, Top-N, and filters on `.display`

These features let the instance do work that would otherwise need a full scan. `servicenow_aggregate` asks the Aggregate
API for counts, sums, averages, minimums and maximums per group in one request. An optional optimizer rule sends plain SQL
aggregates there too. `ORDER BY ... LIMIT` uses the instance's sort order to find a bound, and filters on the display name
of a reference are sent to the instance. In every case DuckDB keeps the steps that make the result exact.

Facts marked *(measured)* come from read-only probes of a ServiceNow developer instance.

## What the instance does *(measured)*

- `GET /api/now/stats/<table>` has `count` (rows), and sum/avg/min/max per field. There is **no count per field**.
- `avg` is rounded: 4 decimals for an integer, 6 for a decimal field, 8 for a currency.
- The fields in `groupby_fields` come in **another order** than requested. `sysparm_limit` is ignored: all groups come in
  one answer (2,743 groups: 1.1 s, 288 KB).
- A condition on an **unknown field in `sysparm_query` is dropped without a word**, as in the Table API: the whole table is
  counted. An unknown field in an aggregate or a group is a 403 "Insufficient rights to aggregate records".
- The API needs more rights than reading: some tables that the Table API returns answer 403.
- It counts rows that row-level rules hide from the user.
- Date-times are UTC, as in the Table API, also for a user in another time zone.
- A condition on a field the user may not read at all is a **403 for the whole query**, in both APIs. After a dot-walk it is
  mostly allowed. Where rights hide a field only in some records, the condition uses the stored value.
- Integers: an empty cell matches neither `=0` nor `<=0`; a literal beyond 32 bits matches nothing; 18,434 cells of integer
  dropdowns were all written in the shortest form.
- A reference to a record of a child class shows the display field of the *referenced* table, not of the class. Without a
  field marked as display it is the field `name`.
- `min`/`max` of a **reference compares the display value** and returns it, not the `sys_id`.
- Sum and average of a currency is a plain number, without the currency. Duration sums read `2063 05:58:43`.
- No value: `""` (sum over no rows, a group of empty values).
- `ORDERBY` puts empty values first, `ORDERBYDESC` last.
- `reference.<display field> = X` finds the same records as comparing the reference's display value, on 14,000 cells of
  16 tables, for display fields of type `string`. It also works when the user may not read the referenced record. Other
  types (`translated_text`) differ.
- The label of a choice value is in `sys_choice`, by any of its languages; a value without a row there is shown as itself
  or as `(2)`.

## 1. `servicenow_aggregate(catalog, table, query, group_by, count, sum, avg, min, max)`

One request. Columns: the group fields, `count BIGINT`, then `sum_<f>`, `avg_<f>`, `min_<f>`, `max_<f>` in the order of
the arguments.

| Field | group | sum | avg | min, max |
|---|---|---|---|---|
| integer, also as a dropdown | its type; dropdown: `STRUCT(value, display, link)` | HUGEINT | DOUBLE | its type / INTEGER |
| decimal, float | DOUBLE | DOUBLE | DOUBLE | DOUBLE |
| currency | refused | DECIMAL(38,4) | DOUBLE | DECIMAL(38,4) |
| duration | INTERVAL | INTERVAL | INTERVAL | INTERVAL |
| date, time, date-time | its type | refused | refused | its type |
| boolean | BOOLEAN | refused | refused | refused |
| text, string dropdown | VARCHAR / STRUCT | refused | refused | refused |
| reference | STRUCT with display | refused | refused | refused (it would compare names) |
| list | refused | refused | refused | refused |

- `count` defaults to true. There is no `having` argument: DuckDB reserves the word, and all groups come in one answer, so
  `WHERE count > 10` around the call does the same.
- Fields may dot-walk (`assigned_to.department`); their type is looked up in the referenced table.
- Cells are found by field name, never by position.
- **Unknown fields and operators in `query` are an error**, because the instance would ignore the condition. A pure parser
  takes the conditions apart (`^`, `^OR`, `^NQ`; `^^` is a `^` in a value) and knows the operators an instance applied when
  asked. Blocks about other tables (`RLQUERY`, `SUBQUERY`), joins and text search are sent as they are; anything else it
  cannot read is an error. `servicenow_query` uses the same check.
- Without groups the answer must be one result; a value that does not parse is an error, never NULL.
- A 403 gets advice: the API needs more rights than reading; the same question as SQL on the table works with read rights.

## 2. Optimizer rule behind `servicenow_aggregate_pushdown` (default false)

The rule lets plain SQL (`count(*)`, `sum`, `min`, `max` with `GROUP BY` over one attached table) be answered by the
Aggregate API without reading the records. It takes only plans it can represent completely. The whole
`Aggregate → [identity Projection]* → Get(servicenow_scan)` is replaced, with no filter left in between, when

- every aggregate is `count(*)`, or `sum`/`min`/`max` with exactly one argument that is an integer column, or `min`/`max`
  of a date-time, without DISTINCT, FILTER or ORDER BY; at least one aggregate;
- every group is a different plain boolean, integer or date-time column; one grouping set, no `GROUPING()`;
- the result types are the ones DuckDB expects (`sum` is HUGEINT).

The new Get has its columns in the aggregate's own order: groups, then aggregates. Without groups it returns one row also
when nothing matches. Not `avg` (rounded) and not `count(col)` (the API cannot). Not text groups: the database merges `abc`
and `ABC`. Not dropdowns or references: what people group by is `.display`, where two values may share one label.
`servicenow_aggregate` serves these.

Off by default, because the server counts rows that the user may not read. On a developer instance the Aggregate API
counted 183 rows of which the test user could read none.

## 3. `ORDER BY c [DESC] LIMIT n [OFFSET m]`

The result must not depend on the instance's sort order, on ties, on hidden rows or on changes in between. So the
instance's order is only used to **find a bound**, and DuckDB's Top-N stays in the plan:

1. Ask for the first rows in that order, only column `c`: `...^cISNOTEMPTY^ORDERBYDESCc`. Ask for more than k = n + m of
   them (at least 100), because rights may hide some: on a developer instance, rights hid 8 of the 10 newest records. If
   fewer than k are visible and there are more, ask once more for 10,000.
2. If k values decode: let v be the k-th largest of them for DESC, the k-th smallest for ASC. k rows with `c >= v` (ASC:
   `c <= v`) exist, so every row of the result fulfils that.
3. Scan with `^c>=v` (`^c<=v`) added. **The first page must bring k rows with a value**, because records may have changed
   since step 1. If it does, these k rows prove the bound for this scan. If not, the bound is dropped and the normal scan
   starts over; nothing has been returned yet.

On any failure of step 1 (one attempt, 10 seconds) the normal scan runs. All this happens when the scan starts, not while
planning, so `EXPLAIN` and `PREPARE` send nothing.

Conditions: no filter left above the scan (its rows might not count); `c` is the first sort key (more may follow, the
bound is inclusive) and an INTEGER, BIGINT or TIMESTAMP column, whose comparisons are exact; NULLS LAST, DuckDB's default
for both directions; k at most 1,000 (the page grows to k, unless `servicenow_page_size` is set). Decimals are read as
DOUBLE, where different values can tie; dates are not verified; text is sorted by another collation.

Usually this costs two small requests more and no full scan. If many records share the value v
(`ORDER BY reassignment_count`), it saves little.

## 4. Dropdown comparisons become EXACT where they are

`priority.value = '1'` was always sent, but DuckDB checked it again, because text comparison ignores case. For a dropdown
stored as an integer and literals that are 32-bit integers in their shortest form (`1`, `-5`, not `01`, `-0`), the
database compares numbers, so the filter is EXACT. Sections 2 and 3 need this, because most real queries filter on `state`
or `priority`.

## 5. Filters on `.display` of a reference (SUPERSET: DuckDB always checks again)

`caller_id.display = 'Abel Tuter'` → `caller_id.name=Abel Tuter`, also `IN`, prefix, suffix and contains. Only for the type
`reference` (not `document_id`), and only if exactly one field, or else `name`, is the referenced table's display field and
is a plain `string` without choices. This needs the referenced table's columns: one or two requests the first time, then
cached. The condition is optional: if the instance answers 403, the scan starts again without it. Looking up the display
field never fails a query.

A referenced table that extends another may show a different inherited field (`sys_dictionary_override.display_override`).
The condition is sent only if the instance has no such override for the table and its ancestors: the raw count tells, also
when rights hide the rows.

## Not built

- **Labels of dropdowns** (`priority.display = '1 - Critical'` through `sys_choice`). A user may not see every row of
  `sys_choice` (ACLs, domains, before-query rules), and a value missing there would silently lose records. Filter on
  `.value`.
- **`DECIMAL(p,s)`** from the dictionary's `scale=` attribute: few columns have it, values are stored with the type's own
  precision, and the change would alter types of existing queries. Money fields are `currency` and exact already.
- **Top-N on text** such as `number`; use `sys_created_on`.
- **Minimum and maximum of text** in `servicenow_aggregate`: another order than SQL's under the same name.
- Counting rows first for DuckDB's join order: a request per plan.
- A separate EXPLAIN line for the optional condition of §5.

## Tests (red first)

- Contract tests on the mock and on a developer instance: group order, dropped conditions, rounding, text groups merged by
  case, empty groups, reference min/max, order of empty values, integer dropdown comparisons, dot-walk on display, labels.
- `test/sql/mock/{aggregate,aggregate_pushdown,topn,display_filters}.test`, each with the request log; a differential run
  with pushdown on and off over random ORDER BY/LIMIT/filters (`pushdown_fuzz.test`, `topn_fuzz.test`,
  `aggregate_fuzz.test`).
- A mock fault that sorts wrongly and one that hides rows: Top-N must still be right.
- Story `service_desk_lead.test`: backlog by priority and group, oldest open tickets, tickets of one caller by name.
