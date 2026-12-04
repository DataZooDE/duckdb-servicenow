# Phase 6: parallel keyset scans and the rate governor (design note)

Goal (BRD acceptance 2): a 1M-row scan with 4 streams runs at least 3 × the single-stream baseline
(`docs/perf.md`: 4,453 rows/s at 200 ms latency), returns exactly the same rows, and stays polite under
429/503. HLD §8 is the starting point; deviations are marked **[≠HLD]**.

## Today

One thread, one `SnClient`, one page at a time: `<pushed>^sys_id><last>^ORDERBYsys_id`, limit 1000. A
`PageCursor` (pure) decides when a scan is finished: a short page is not the end (limit caps, row ACLs);
the absence of `rel="next"` is.

## 1. When to partition

- The first page is always read by one stream. Most queries end there, with one request. **[≠HLD:** the
  HLD asks for a COUNT before every scan, which would double the latency of small queries.**]**
- If the first page says there is more, one Aggregate API call counts the rest
  (`<pushed>^sys_id><last>`, `sysparm_count=true`). If the count fails (no right on the stats API), or is
  at most `servicenow_partition_threshold` (50,000), the scan stays on one stream.
- The count is only an estimate for splitting. It never decides when a scan ends.

## 2. Partitions

A partition is a key range `[lo, hi)` on `sys_id`, open at the ends. Its requests are
`<pushed>^sys_id>=lo^sys_id<hi^ORDERBYsys_id`, then `^sys_id><last>^sys_id<hi`. For any total order the
instance uses, ranges built from one sorted list of boundaries are a partition: no row twice, none
missing, also for hand-made ids such as `global`.

- **Default split:** `N = min(max_streams × 4, ceil(count / page_size))` equal slices of the 128-bit hex
  space after `last`.
- **Skew:** real tables contain imported, non-random ids. A stream that has read a full page checks
  its own density: the share of its range's key space the page covered against the rows expected. If
  the estimated rest is more than twice the average partition and the queue is empty, **the stream splits
  its own remaining range** before its next request: one COUNT for `(last, hi)` and up to `max_streams - 1`
  probes (`ORDERBYsys_id`, `sysparm_offset = i × rest / k`, limit 1, `sys_id` only), then it queues the upper
  parts. The owner splits between its own requests, so no page in flight can overlap a new range.
- **`sys_created_on` fallback** (HLD §8, requested): if a split produces no new boundary (probes refused, or
  all boundaries equal), the remaining range is partitioned by `sys_created_on` between the Aggregate
  API's MIN and MAX, with one extra partition for empty values, each still paged by `sys_id`.

## 3. Threads

- `MaxThreads` = `servicenow_max_streams` (default 4, capped by DuckDB's `threads`).
- **Global state** (mutex + condition variable): queue of ranges, number of active streams, first page.
- **Local state** per thread: its range, `PageCursor`, parsed page, and its own `SnClient` with one keep-alive
  connection. Today every request opens a new TLS connection.
- A thread without work waits on the condition variable in 100 ms slices, checking for cancellation,
  until a range arrives or no stream is active. It must not return early, because DuckDB would then end its
  pipeline task, and a later split would have no thread.
- The scan declares that it has no fixed order (`OrderPreservationType::NO_ORDER`), otherwise DuckDB runs `CREATE TABLE AS`
  and `COPY` from it on one thread.
- The error of one stream stops the others at their next request.

## 4. Rate governor

One per instance (base URL) and process, shared by all connections and catalogs:

- Pure state machine with an injected clock: `limit` (starts at `max_streams`), `in_flight`, `successes`,
  `not_before`.
- `Acquire` waits while `in_flight >= limit` or now < `not_before`. Every HTTP attempt to the instance takes
  a permit, including metadata and token requests.
- 429 or 503: `limit = max(1, limit / 2)`, at most once per 1 s so that a burst of simultaneous 429s counts once.
  `Retry-After` sets `not_before` for the whole instance, capped at 60 s as today.
- 50 successes in a row: `limit + 1`, up to `max_streams` of the connection asking.
- No token bucket **[≠HLD]**: the instance's own limits are unknown to us; AIMD finds them.
- A page that ends in a transaction-quota cancellation (A-13) halves that stream's page size, at least 50,
  and repeats the page. Otherwise the query fails as today.

## 5. Decoding

`Value`/`SetValue` is replaced by direct vector writes per column kind, as a refactoring with all suites
green, before the parallel work. Memory is bounded by one response body plus its parsed document per
stream. **[≠HLD:** the HLD's incremental parser is not needed for a bounded page.**]**

## 6. Tests

- Catch2: split points, density estimate, governor transitions with a fake clock, a simulation that runs
  random key sets, caps and hidden rows through partitions and asserts that each key is read exactly once.
- Mock SQL: 1M-row checksum equals the single-stream one; the same under a 429 storm, single 503s, dropped
  connections, a skewed table (90 % of ids share a prefix), row ACLs and a limit cap; `max_streams = 1` sends
  the same requests as today.
- ThreadSanitizer over the concurrent suites.
- Story: `CREATE TABLE AS` and `COPY TO` Parquet from a large throttled table, and cancelling it.

## Questions for the reviewers

1. Is the self-split free of races and of lost or repeated rows, also with PageCursor's stepping over hidden
   pages (`sysparm_offset`)?
2. Is the `sys_created_on` fallback worth its complexity, given that offset probes handle any distribution?
3. Blocking DuckDB worker threads on HTTP and on the condition variable: acceptable, or use DuckDB's async
   source (BLOCKED) on both 1.5.6 and 2.0.1?
4. Governor shared across connections with different `servicenow_max_streams`: what should win?
