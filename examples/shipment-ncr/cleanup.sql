-- cleanup.sql: delete every incident and problem the example created (correlation_id = the tag), nothing else.
ATTACH '' AS sn_delete (TYPE servicenow, SECRET sn, READ_ONLY false, ALLOW_DELETE true);

DELETE FROM sn_delete.incident WHERE correlation_id = getvariable('tag');
DELETE FROM sn_delete.problem WHERE correlation_id = getvariable('tag');

.mode box
SELECT (SELECT count(*) FROM sn.incident WHERE correlation_id = getvariable('tag')) AS incidents_left,
       (SELECT count(*) FROM sn.problem WHERE correlation_id = getvariable('tag')) AS problems_left;
