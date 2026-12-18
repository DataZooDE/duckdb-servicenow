-- 08_problem.sql: the proposal goes back to ServiceNow, where it is decided. One problem per proposed carrier
-- change (route, receiving carrier) with its numbers; the confirmed complaints are its evidence. Nothing is changed
-- in SAP: the planner signs off the problem, then changes the carrier.

.mode trash
SELECT CASE WHEN count(*) > 0
            THEN error('problems tagged ' || getvariable('tag') || ' exist already: run cleanup first') END
FROM sn.problem WHERE correlation_id = getvariable('tag');

-- one proposal per route and receiving carrier; its sys_id is chosen here so the incidents can name it
CREATE OR REPLACE TABLE proposal AS
WITH m AS (
    SELECT route, from_carrier, to_carrier, count(*) AS flows, round(sum(per_week), 1) AS per_week,
           round(sum(saving_eur_quarter)) AS saving_eur,
           string_agg(customer_name || ' (' || coalesce(tier, '-') || ', ' || round(per_week, 1) || '/week)', E'\n'
                      ORDER BY saving_eur_quarter DESC) AS flow_list
    FROM flow_move GROUP BY ALL
)
SELECT replace(uuid()::VARCHAR, '-', '') AS sys_id, m.*, f.carrier_name AS from_name, t.carrier_name AS to_name,
       fr.late_share AS from_late, tr.late_share AS to_late, rt.route_name
FROM m
JOIN sap_carrier f ON f.carrier = m.from_carrier
JOIN sap_carrier t ON t.carrier = m.to_carrier
JOIN carrier_late_rate fr ON fr.carrier = m.from_carrier
JOIN carrier_late_rate tr ON tr.carrier = m.to_carrier
JOIN sap_route rt USING (route);

-- the evidence: confirmed late and damage complaints against the carrier that loses flows, by route
CREATE OR REPLACE TABLE evidence AS
SELECT n.sys_id AS incident, n.number, n.route, n.carrier, n.finding, n.penalty_eur,
       coalesce(p.sys_id, (SELECT sys_id FROM proposal ORDER BY saving_eur DESC LIMIT 1)) AS problem
FROM ncr_finding n
LEFT JOIN proposal p ON p.route = n.route AND p.from_carrier = n.carrier
WHERE n.carrier IN (SELECT from_carrier FROM proposal)
  AND (n.finding LIKE 'late: carrier%' OR n.finding LIKE 'damage%');

-- the week's options for the free truck, as one text for the largest proposal
SET VARIABLE truck_options = (
    SELECT 'This week, before the plan starts: one ' || round((SELECT spare_truck_kg FROM planner_input) / 1000) || ' t truck is free. '
           || 'Options (open deliveries of the flows, ' || (SELECT count(*) FROM open_delivery) || ' in all):' || E'\n'
           || string_agg(strategy || ': ' || n || ' deliveries for ' || customers || ' customers, EUR '
                         || penalty_avoided || ' penalties avoided, EUR ' || value_eur || ' goods value, '
                         || plat_gold || ' for platinum/gold customers', E'\n' ORDER BY penalty_avoided DESC)
    FROM (SELECT t.strategy, count(*) AS n, count(DISTINCT o.customer) AS customers,
                 round(sum(o.penalty_avoided_eur))::BIGINT AS penalty_avoided, round(sum(o.value_eur))::BIGINT AS value_eur,
                 count(*) FILTER (o.tier IN ('PLAT', 'GOLD')) AS plat_gold
          FROM truck_choice t JOIN open_delivery o USING (delivery) GROUP BY t.strategy));

BEGIN;

INSERT INTO snw.problem (sys_id, short_description, description, urgency, impact, first_reported_by_task, correlation_id)
SELECT p.sys_id,
       'Route ' || p.route || ': move ' || p.flows || ' customer flows from ' || p.from_name || ' to ' || p.to_name,
       concat_ws(E'\n',
         'Proposal for next quarter (13 weeks), from SAP (deliveries, shipments, freight, contracts) and the confirmed complaints.',
         'Route ' || p.route || ' (' || p.route_name || '): ' || p.per_week || ' deliveries per week move.',
         p.from_name || ' was late on ' || round(100 * p.from_late, 1) || ' % of its deliveries in the last 26 weeks, '
           || p.to_name || ' on ' || round(100 * p.to_late, 1) || ' %.',
         'Expected saving: EUR ' || p.saving_eur::BIGINT || ' in contract penalties and freight over the quarter.',
         'Flows:', p.flow_list,
         'Evidence: ' || coalesce((SELECT string_agg(e.number, ', ' ORDER BY e.number) FROM evidence e WHERE e.problem = p.sys_id),
                                  'no complaint on this route'),
         CASE WHEN p.saving_eur = (SELECT max(saving_eur) FROM proposal) THEN E'\n' || getvariable('truck_options') END),
       {'value': '2'}, {'value': '2'},
       (SELECT {'value': max_by(e.incident, e.penalty_eur)} FROM evidence e WHERE e.problem = p.sys_id),
       getvariable('tag')
FROM proposal p;

COMMIT;

.mode box
SELECT count(*) AS problems, list(DISTINCT status) AS status FROM servicenow_last_commit();

-- the incidents name their problem in a work note (this instance's user may not write incident.problem_id)
CREATE OR REPLACE TABLE problem_number AS
SELECT sys_id, number FROM sn.problem WHERE correlation_id = getvariable('tag');

UPDATE snw.incident i
SET work_notes = 'Evidence for ' || pn.number || ' (proposed carrier change, see the problem).', state = {'value': '2'}
FROM evidence e JOIN problem_number pn ON pn.sys_id = e.problem
WHERE i.sys_id = e.incident;

SELECT pn.number, p.route, p.to_name, p.flows, p.per_week, p.saving_eur, count(e.incident) AS evidence_incidents
FROM proposal p JOIN problem_number pn USING (sys_id) LEFT JOIN evidence e ON e.problem = p.sys_id
GROUP BY ALL ORDER BY p.saving_eur DESC;
