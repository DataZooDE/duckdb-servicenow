# Phase 6: parallel keyset scans and the rate governor

Goal (BRD acceptance 2): a 1M-row scan with 4 streams runs at least 3 × the single-stream baseline
(`docs/perf.md`: 4,453 rows/s at 200 ms latency), returns exactly the same rows, and stays polite under
429/503. Revised after the design review of 2026-12-04 (`docs/decisions.md`); deviations from HLD §8 are
marked **[≠HLD]**.

## 1. Planning: page 1, then ranges

- `InitGlobal` reads the first page with the interruptible client. Most queries end there, with one request.
- The scan stays on one stream, exactly as before this phase, if any of these holds:
  - page 1 was the last one,
  - `servicenow_max_streams` is 1,
  - the estimated rest is at most `servicenow_partition_threshold` (50,000),
  - the last `sys_id` of page 1 is not 32 lower-case hex digits.
- **Estimate without a request:** page 1 read `n` rows from a known share of the hex key space. **[≠HLD:**
  no COUNT. It would double the latency of small queries, can run for minutes on an unindexed filter, and
  only tunes speed.**]**
- Otherwise the key space after page 1 is cut into `min(max_streams × 4, estimated pages)` slices:
  strictly increasing 32-digit lower-case hex boundaries, all greater than the last id of page 1. The
  first slice starts with an exclusive `sys_id>last`; the last one is open at the top.

Requests of a slice: `<pushed>^sys_id>=lo^sys_id<hi^ORDERBYsys_id`, then `^sys_id><last>^sys_id<hi`.

**Guard:** if a returned hex id lies outside its slice, the query fails. An instance that ignored a bound
would otherwise return rows twice. A contract test checks that `[-,a) [a,b) [b,-)` are disjoint and complete.

## 2. Skew, without probes

Imported ids can share a prefix, and then one slice holds most rows. After each page of a slice, its
stream compares the key distance the page covered with the rest of its slice. If the estimate is more than
8 pages and fewer ranges are queued than streams exist, it cuts off work for others, at geometric distances
that follow the density it just saw:

- `k` ranges of 8 pages' width each, directly after its current position, and one range for everything above;
- in one critical section: its own upper bound drops to the first cut **and** the new ranges are queued;
- new ranges start with a fresh cursor (offset 0); no request is made, so nothing can fail half-way.

A wrong estimate costs empty requests, never rows. A range that is still too dense splits again.

## 3. Threads never wait for each other

- `MaxThreads` = `min(max_streams, ranges)`, or 1. Page 1 is emitted by whichever thread comes first.
- A thread takes a range from the queue, reads it to the end, takes the next, and **returns when the queue is
  empty**. No condition variable: with `LIMIT`, DuckDB stops calling a scan without telling it, and waiting
  threads would hang; streaming results and a second query could starve as well.
- Local state per thread: range, `PageCursor`, parsed page, and an `SnClient` with one keep-alive connection.
- A chunk is returned at the end of a page, so `LIMIT 10` does not fetch a second one to fill it.
- Row ids come from one atomic counter, reserved per chunk.
- `NO_ORDER` only when the scan is parallel: otherwise DuckDB runs `CREATE TABLE AS` and `COPY` on one thread.
  Rows then no longer arrive in `sys_id` order; the README says so.
- The first error sets a shared stop flag, which every wait and every request checks.

## 4. Rate governor

One per instance and process, shared by all connections. Pure state machine with an injected clock.

- A permit covers one HTTP attempt, nothing else: it is released before sleeping, parsing or refreshing a
  token (otherwise a token refresh at limit 1 would wait for itself).
- Two limits: each scan is bounded by its own `max_streams`; the shared **window** exists only after the
  first 429/503. Effective limit: `min(window, largest max_streams among active scans)`.
- 429/503: `window = max(1, min(window, in_flight) / 2)`. Permits carry an epoch; answers to requests from
  before the last cut do not cut again. `Retry-After` extends `not_before` for the whole instance and never
  shortens it; without the header, a shared exponential backoff applies.
- 50 successes of the current epoch add one, until the window is gone.
- No token bucket **[≠HLD]**: the instance's limits are unknown; AIMD finds them.
- Not in this phase: halving the page size after a transaction-quota cancellation (A-13). Nobody has captured
  that answer yet; the error already advises a smaller `servicenow_page_size`.

## 5. Order of work, each slice red → green

1. Range contract test; the mock compares and sorts ids with one collation; a mock fault that drops `<`.
2. Catch2: hex arithmetic, slices, skew cuts, and a simulation that reads random key sets (clustered,
   non-hex, hidden pages, limit caps) exactly once. Governor with a fake clock.
3. SQL with hard timeouts on both lines: `LIMIT 10` on a small and a large table, an error further up the plan
   during a parallel scan, two large scans with `threads = 2`, a streaming result abandoned half-way, distinct row
   ids; the 1M-row checksum plain, under a 429 storm, 503s, dropped connections, skew and row ACLs.
4. Story: `CREATE TABLE AS` and `COPY TO` Parquet from a throttled table; cancelling it.
5. ThreadSanitizer over the concurrent suites. `perf_scan.sh` with 1 and 4 streams on the same build, peak
   memory with wide rows, and the skewed table.
6. Direct vector writes (HLD §7.3) as a refactoring with all suites green, measured on its own.

## As built (2026-12-04), where it differs from the text above

- **Default 2 streams**, not 4 (product owner; HLD §8 amended). `servicenow_max_streams` takes 1 to 32.
- **Threshold by time:** several streams when more than 3 pages and about 4 s remain, judged by the first page.
  `servicenow_partition_threshold` (rows) overrides it. A LIMIT counts as all that is needed.
- **Metadata and tokens** are governed, too, but wait only for a throttled instance, never for the streams of a scan.
- **Slower answers:** two large pages in a row that take more than 2 s and 3 times as long per row as the first page
  halve the streams, without a pause. Other integrations queue long before a 429 appears.
- **Page size:** calculated from the columns, halved after a time-out or a cancelled transaction (`sn_page_size`).
- **A stream stopped by another one's error** ends without an error of its own, so the query shows the cause.
- `NO_ORDER` is set whenever more than one stream is allowed: DuckDB asks before the first page is read.
- **No `sys_created_on` fallback** (product owner): tables with unusual ids are read on one stream.
- Direct vector writes are still open; the instance, not decoding, is the limit in every measurement so far.
- **After review 5:** the slow-answer rule and the threshold use the time of the successful HTTP attempt only. A window that
  comes from slow answers does not bind metadata; one from a 429 or 503 does. A
  LIMIT directly above the scan stops the other streams once enough rows are handed out.
- **Recovery:** a window grows by one stream after 50 successes or after a minute, whichever comes first, also while nothing runs.
  Otherwise last night's throttle would slow down tonight's load.
