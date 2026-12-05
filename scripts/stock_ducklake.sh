#!/usr/bin/env bash
# servicenow_sync into a DuckLake catalog, in the stock DuckDB CLI with the loadable extension. Called by smoke_loadable.sh with
# CLI, EXT and SERVICENOW_MOCK_URL set. Not a sqllogictest: DuckDB's test runner is its own build of DuckDB, and the officially
# built ducklake binary crashes in it (not in the stock CLI or the Python client).
set -euo pipefail
DIR="$(mktemp -d)"
trap 'rm -rf "$DIR"' EXIT
U="$SERVICENOW_MOCK_URL"
PRE="LOAD '$EXT'; INSTALL ducklake; LOAD ducklake; SET servicenow_allow_insecure_loopback = true;
CREATE SECRET sn (TYPE servicenow, INSTANCE '$U', USERNAME 'admin', PASSWORD 'mockpass');
ATTACH '' AS sn (TYPE servicenow, SECRET sn);
ATTACH '' AS snd (TYPE servicenow, SECRET sn, READ_ONLY false, ALLOW_DELETE true);
ATTACH 'ducklake:$DIR/sync.ducklake' AS lake (DATA_PATH '$DIR/files');
CREATE MACRO expect(ok, what) AS CASE WHEN ok THEN 'ok' ELSE error('ducklake: ' || what) END;
CREATE MACRO run() AS TABLE SELECT * FROM servicenow_sync('sn', 'incident', target := 'lake.main.incident',
  query := 'correlation_id=sync_lake', fields := ['short_description', 'correlation_id']);
CREATE MACRO snapshots() AS (SELECT max(snapshot_id) FROM ducklake_snapshots('lake'));"
SAME="(SELECT count(*) FROM (
  (SELECT sys_id, short_description FROM sn.incident WHERE correlation_id = 'sync_lake' EXCEPT SELECT sys_id, short_description FROM lake.main.incident)
  UNION ALL
  (SELECT sys_id, short_description FROM lake.main.incident EXCEPT SELECT sys_id, short_description FROM sn.incident WHERE correlation_id = 'sync_lake')))"
sql() { "$CLI" -unsigned -noheader -list -bail -c "$PRE $1" 2>&1; }
fail() { echo "FAIL: ducklake: $1"; echo "$2"; exit 1; }

out="$(sql "SELECT servicenow_mock_http('POST', '$U/__mock/reset');
INSERT INTO snd.incident (short_description, correlation_id) SELECT 'lake ' || i, 'sync_lake' FROM range(5) t(i);
SELECT expect(mode = 'full' AND inserted = 5, 'first run loads 5') FROM run();
SELECT expect($SAME = 0, 'mirror equals source after the first run');
UPDATE snd.incident SET short_description = 'lake changed' WHERE short_description = 'lake 1';
DELETE FROM snd.incident WHERE short_description = 'lake 2';
SELECT expect(mode = 'incremental' AND updated = 1 AND deleted = 1, 'second run: 1 updated, 1 deleted') FROM run();
SELECT expect($SAME = 0, 'mirror equals source after the second run');
SELECT expect((SELECT count(*) FROM lake._servicenow.sync_state) = 1, 'the state lives in the lake');
SELECT servicenow_mock_http('POST', '$U/__mock/faults', '[{\"path\": \"/api/now/table/incident\", \"status\": 500, \"message\": \"Internal error\", \"times\": 50}]');")" || fail "runs" "$out"

# a failed run: an error, and the mirror unchanged
if out="$(sql "CALL servicenow_sync('sn', 'incident', target := 'lake.main.incident', query := 'correlation_id=sync_lake', fields := ['short_description', 'correlation_id']);")"; then
	fail "the failed run did not fail" "$out"
fi
echo "$out" | grep -q 'ServiceNow 500 on GET /api/now/table/incident' || fail "the failed run's error" "$out"

out="$(sql "SELECT servicenow_mock_http('POST', '$U/__mock/faults', '[]');
SELECT expect($SAME = 0 AND (SELECT count(*) FROM lake.main.incident) = 4, 'a failed run leaves the mirror unchanged');
SET VARIABLE before = snapshots();
SELECT expect(updated = 0, 'third run') FROM run();
SELECT expect(snapshots() - getvariable('before') = 2, 'a run is two snapshots: the claim, then all its changes');
SELECT 'ducklake ok';")" || fail "after the failed run" "$out"
[ "$(echo "$out" | tail -1)" = "ducklake ok" ] || fail "unexpected output" "$out"
echo "ok: mirror into DuckLake"
