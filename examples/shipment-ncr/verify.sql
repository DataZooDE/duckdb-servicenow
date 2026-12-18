-- verify.sql: what the example left on the instance, read back
.mode box
SELECT state.display AS state, count(*) AS incidents FROM sn.incident WHERE correlation_id = getvariable('tag') GROUP BY ALL ORDER BY 2 DESC;
SELECT number, short_description, first_reported_by_task.display AS first_reported_by FROM sn.problem WHERE correlation_id = getvariable('tag') ORDER BY number;
.mode line
SELECT number, description FROM sn.problem WHERE correlation_id = getvariable('tag') ORDER BY length(description) DESC LIMIT 1;
SELECT i.number, i.short_description, j.value AS last_work_note
FROM sn.incident i
JOIN sn.sys_journal_field j ON j.element_id = i.sys_id AND j.element = 'work_notes'
WHERE i.correlation_id = getvariable('tag') AND i.short_description LIKE 'Late delivery%'
QUALIFY row_number() OVER (PARTITION BY i.number ORDER BY j.sys_created_on) = 1
ORDER BY i.number LIMIT 1;
