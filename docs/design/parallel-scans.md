# Parallel keyset scans and the rate governor

A large table is read by several requests at a time ("streams"). The scan cuts the `sys_id` key space into ranges, and
each stream reads its ranges with keyset paging. One rate governor per instance shares the requests among all scans and
backs off when the instance throttles (429, 503) or slows down. On the mock, four streams read 1M rows 3.8 times as fast
as one stream, with the same checksum (`docs/perf.md`).

Design targets: a 1M-row scan with 4 streams runs at least 3 times as fast as one stream at 200 ms latency, returns exactly
the same rows, and stays polite under 429 and 503.

## 1. Planning: page 1, then ranges

- `InitGlobal` reads the first page with the interruptible client. Most queries end there, with one request.
- The scan stays on one stream if any of these holds:
  - page 1 was the last one,
  - `servicenow_max_streams` is 1 (default 2, range 1 to 32),
  - the rest is small: by default, not more than 3 pages and about 4 s of reading remain, judged by the time of the first
    page's successful HTTP attempt. `servicenow_partition_threshold` (rows) overrides this. A LIMIT counts as all that is
    needed,
  - the last `sys_id` of page 1 is not 32 lower-case hex digits. Tables with other ids are always read on one stream;
    there is no fallback to `sys_created_on`.
- **Estimate without a request:** page 1 read `n` rows from a known share of the hex key space. There is no COUNT: it would
  double the latency of small queries, can run for minutes on an unindexed filter, and only tunes speed.
- Otherwise the key space after page 1 is cut into `min(max_streams × 4, estimated pages)` slices: strictly increasing
  32-digit lower-case hex boundaries, all greater than the last id of page 1. The first slice starts with an exclusive
  `sys_id>last`; the last one is open at the top.

Requests of a slice: `<pushed>^sys_id>=lo^sys_id<hi^ORDERBYsys_id`, then `^sys_id><last>^sys_id<hi`.

**Guard:** if a returned hex id lies outside its slice, the query fails. An instance that ignored a bound would otherwise
return rows twice. A contract test checks that `[-,a) [a,b) [b,-)` are disjoint and complete.

## 2. Skew, without probes

Imported ids can share a prefix, and then one slice holds most rows. After each page of a slice, its stream compares the
key distance the page covered with the rest of its slice. If the estimate is more than 8 pages and fewer ranges are queued
than streams exist, it cuts off work for others, at geometric distances that follow the density it just saw:

- `k` ranges of 8 pages' width each, directly after its current position, and one range for everything above;
- in one critical section: its own upper bound drops to the first cut **and** the new ranges are queued;
- new ranges start with a fresh cursor (offset 0); no request is made, so nothing can fail half-way.

A wrong estimate costs empty requests, never rows. A range that is still too dense splits again.

## 3. Threads never wait for each other

- `MaxThreads` = `min(max_streams, ranges)`, or 1. Page 1 is emitted by whichever thread comes first.
- A thread takes a range from the queue, reads it to the end, takes the next, and **returns when the queue is empty**.
  There is no condition variable: with `LIMIT`, DuckDB stops calling a scan without telling it, and waiting threads would
  hang; streaming results and a second query could starve as well.
- Local state per thread: range, `PageCursor`, parsed page, and an `SnClient` with one keep-alive connection.
- A chunk is returned at the end of a page, so `LIMIT 10` does not fetch a second page to fill it.
- Row ids come from one atomic counter, reserved per chunk.
- `NO_ORDER` is set whenever more than one stream is allowed, because DuckDB asks before the first page is read. Rows then
  do not arrive in `sys_id` order; the README says so. With one stream, DuckDB runs `CREATE TABLE AS` and `COPY` on one
  thread, in `sys_id` order.
- The first error sets a shared stop flag, which every wait and every request checks. A stream stopped by another stream's
  error ends without an error of its own, so the query shows the cause.
- A LIMIT directly above the scan stops the other streams when enough rows are handed out. A LIMIT that is not directly
  above the scan (a local filter in between) may wait for a stream that pauses.

## 4. Rate governor

One governor per instance and process, shared by all connections. It is a pure state machine with an injected clock.

- A permit covers one HTTP attempt, nothing else. It is released before sleeping, parsing or refreshing a token (otherwise
  a token refresh at limit 1 would wait for itself).
- Two limits: each scan is bounded by its own `max_streams`; the shared **window** exists only after the first 429 or 503,
  or after slow answers (below). Effective limit: `min(window, largest max_streams among active scans)`.
- 429 or 503: `window = max(1, min(window, peak) / 2)`, `peak` being the most requests in flight in the last 10 to 20 s. Permits carry an epoch; answers to requests from before the
  last cut do not cut again. `Retry-After` extends `not_before` for the whole instance and never shortens it; without the
  header, a shared exponential backoff applies. The pause holds for all logins of this process on that instance.
- **Slow answers:** two large pages in a row that take more than 2 s and 3 times as long per row as the first page halve the
  streams, without a pause. Other integrations on the instance queue long before a 429 appears. Only the time of the
  successful HTTP attempt counts, not time spent waiting in our own queue.
- Metadata and token requests are governed too, but they wait only for a throttled instance, never for the streams of a
  scan. A window that comes from slow answers does not bind them; a window from a 429 or 503 does.
- **Recovery:** after one 429 every success adds a stream, so the scan is soon back at full speed. Every further 429 makes that four times
  slower, and a calm minute undoes one step; slow answers start at the fourth step. The window also grows by one stream a minute without
  any success. The rule and its simulation are in the library: `datazoo-oauth2/docs/design/http-core.md`, Governor.
- No token bucket: the instance's limits are unknown, and AIMD finds them.
- **Page size:** calculated from the columns a query reads (200 to 10,000 rows) unless `servicenow_page_size` is set. A page
  is also bounded to 64 MB. After a time-out or a cancelled transaction (a transaction quota), the page size is halved.
  Pages do not grow again during the scan.

## 5. Tests

1. Range contract test. The mock compares and sorts ids with one collation; a mock fault drops `<`.
2. Catch2: hex arithmetic, slices, skew cuts, and a simulation that reads random key sets (clustered, non-hex, hidden
   pages, limit caps) exactly once. The governor with a fake clock.
3. SQL with hard timeouts on DuckDB 2.0.1 and 1.5.6: `LIMIT 10` on a small and a large table, an error further up the plan
   during a parallel scan, two large scans with `threads = 2`, a streaming result abandoned half-way, distinct row ids; the
   1M-row checksum plain, under a 429 storm, 503s, dropped connections, skew and row ACLs.
4. Story: `CREATE TABLE AS` and `COPY TO` Parquet from a throttled table; cancelling it.
5. ThreadSanitizer over the concurrent suites (run locally). `scripts/perf_scan.sh` with 1 and 4 streams on the same build,
   peak memory with wide rows, and the skewed table.

## Not built

- Direct vector writes while decoding. In every measurement so far, the instance, not decoding, is the limit.
