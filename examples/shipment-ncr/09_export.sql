-- 09_export.sql: the results the dashboard shows, as Parquet files in dashboard/data. Local only.
-- The dashboard (dashboard/carrier-decision.sql) reads nothing else: no SAP, no ServiceNow, no credentials.

-- complaints and what SAP showed, with the problem each one is evidence for
COPY (
    SELECT f.number, f.short_description, f.claim, f.finding, f.delivery, f.customer_name, f.tier, f.route,
           f.carrier_name, f.requested, f.goods_issue, f.pod, f.days_late, f.carrier_delay_days, f.penalty_eur,
           pn.number AS problem
    FROM ncr_finding f
    LEFT JOIN evidence e ON e.incident = f.sys_id
    LEFT JOIN problem_number pn ON pn.sys_id = e.problem
) TO 'dashboard/data/complaints.parquet';

-- every delivery of the road routes per week and carrier: deliveries, carrier late, penalties
COPY (
    SELECT date_trunc('week', goods_issue)::DATE AS week, route, carrier_name, count(*) AS deliveries,
           count(*) FILTER (carrier_late) AS carrier_late, count(*) FILTER (customer_late) AS customer_late,
           count(*) FILTER (dispatched_late) AS dispatched_late,
           sum(penalty_eur) FILTER (carrier_late AND NOT dispatched_late) AS penalty_carrier_eur,
           sum(penalty_eur) AS penalty_eur
    FROM delivery_fact
    WHERE route IN ('DE0001', 'EU0002', 'EU0003') AND goods_issue < (SELECT week - 28 FROM cut)
    GROUP BY ALL
) TO 'dashboard/data/carrier_week.parquet';

COPY (SELECT * FROM carrier_risk) TO 'dashboard/data/carrier_risk.parquet';
COPY (SELECT * FROM carrier_late_rate) TO 'dashboard/data/carrier_late_rate.parquet';
COPY (SELECT * FROM carrier_capacity) TO 'dashboard/data/carrier_capacity.parquet';

-- volume: history and forecast in one series per route
COPY (
    SELECT route, week, deliveries, NULL::DOUBLE AS deliveries_low, NULL::DOUBLE AS deliveries_high, 'Actual' AS series
    FROM route_week
    UNION ALL
    SELECT route, week, deliveries, deliveries_low, deliveries_high, 'Forecast' FROM volume_forecast
) TO 'dashboard/data/volume.parquet';
COPY (SELECT * FROM volume_check) TO 'dashboard/data/volume_check.parquet';

-- the two decisions
COPY (
    SELECT p.*, m.to_carrier, ca.carrier_name AS to_carrier_name, pn.number AS problem
    FROM flow_plan p
    LEFT JOIN flow_move m USING (flow_id)
    LEFT JOIN sap_carrier ca ON ca.carrier = m.to_carrier
    LEFT JOIN proposal pr ON pr.route = p.route AND pr.to_carrier = m.to_carrier
    LEFT JOIN problem_number pn ON pn.sys_id = pr.sys_id
) TO 'dashboard/data/flows.parquet';
COPY (
    SELECT o.*, list(t.strategy ORDER BY t.strategy) FILTER (t.strategy IS NOT NULL) AS strategies
    FROM open_delivery o LEFT JOIN truck_choice t USING (delivery)
    GROUP BY ALL
) TO 'dashboard/data/open_deliveries.parquet';
COPY (SELECT * FROM planner_input) TO 'dashboard/data/planner_input.parquet';

-- the run: when, and what it wrote
COPY (
    SELECT (SELECT today FROM anchor) AS data_today, (SELECT week FROM cut) AS cut_week,
           now()::TIMESTAMP AS exported_at,
           (SELECT count(*) FROM ncr_finding) AS complaints,
           (SELECT count(*) FROM problem_number) AS problems
) TO 'dashboard/data/run.parquet';

.mode box
SELECT count(*) AS files FROM glob('dashboard/data/*.parquet');
