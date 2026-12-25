-- @title Which carrier costs us contract penalties, and what do we move?
-- @nav Carrier decision
-- @description Customer complaints from ServiceNow checked against SAP, with the proposal for next quarter and this week's free truck.
-- @owner Logistics planning
-- @group Logistics
-- @tags carriers, penalties, servicenow, sap
--
-- Reader: the logistics planner who signs off the carrier change (the ServiceNow problems) and decides who rides on
-- this week's free truck. Data: the Parquet files 09_export.sql writes from a run of examples/shipment-ncr (SAP via
-- erpl_odata and erpl, ServiceNow via the servicenow extension, anofox_forecast, anofox_optimize); demo company
-- erpl-sap-demo, generated data. Build: dashboard --site . site --data data (see README.md).
--   carrier late    proof of delivery after goods issue plus the route's transit days
--   penalty caused  contract penalty of a delivery the carrier alone made late (goods issue on time)

SELECT 'Which carrier costs us contract penalties, and what do we move?'::DASHBOARD_TITLE;
-- the ERPL design system (erpl.io): ERPL green for actions, ERPL yellow for what is chosen, black ink and hard black
-- lines, Courier headings;
-- the same theme as erpl-theme.json, inline so the static site needs no extra file
SELECT '{"name":"erpl","extends":"light","mode":"light","palette":["#1a9988","#000000","#fff100","#6c757d","#0d5c52","#dc3545"],"sequential":["#fffcc2","#1a9988"],"colors":{"bg":"#f5f5f5","bg2":"#f5f5f5","card":"#ffffff","ink":"#000000","muted":"#6c757d","line":"#000000","heading":"#000000","accent":"#1a9988","accent2":"#1a9988","positive":"#1a9988","negative":"#dc3545","warning":"#e6a100","link":"#147a6c"},"chart":{"grid":"#e9ecef","axis":"#000000"},"font":{"family":"Inter, ''SF Pro Display'', system-ui, sans-serif","display":"''Courier New'', Courier, monospace"},"radius":4,"chrome":{"gradient":false,"background":"plain","kpi_value":"ink","table_zebra":false,"shadow":"none"}}'::THEME;
SELECT 'ERPL · DuckDB meets SAP and ServiceNow'::BRAND;
SELECT 'en-IE'::LOCALE;

CREATE OR REPLACE TEMP TABLE complaints AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/complaints.parquet');
CREATE OR REPLACE TEMP TABLE carrier_week AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/carrier_week.parquet');
CREATE OR REPLACE TEMP TABLE carrier_risk AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/carrier_risk.parquet');
CREATE OR REPLACE TEMP TABLE carrier_late_rate AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/carrier_late_rate.parquet');
CREATE OR REPLACE TEMP TABLE carrier_capacity AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/carrier_capacity.parquet');
CREATE OR REPLACE TEMP TABLE volume AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/volume.parquet');
CREATE OR REPLACE TEMP TABLE volume_check AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/volume_check.parquet');
CREATE OR REPLACE TEMP TABLE flows AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/flows.parquet');
CREATE OR REPLACE TEMP TABLE open_deliveries AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/open_deliveries.parquet');
CREATE OR REPLACE TEMP TABLE planner_input AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/planner_input.parquet');
CREATE OR REPLACE TEMP TABLE run AS SELECT * FROM read_parquet(getvariable('anofox_data') || '/run.parquet');

-- short carrier names for axes and legends
CREATE OR REPLACE TEMP TABLE carrier_short AS
SELECT DISTINCT carrier_name, split_part(carrier_name, ' ', 1) AS carrier FROM carrier_week;

SELECT exported_at::ASOF, 'stale=30d' FROM run;

-- ───────────────────────────────────────────── Decision
SELECT 'Decision'::TAB;
SELECT 'fit'::FIT;

SELECT 'The case in numbers'::GROUP;
SELECT count(*)::METRIC, 'Complaints checked against SAP'::LABEL,
       'Customer complaints recorded as incidents in ServiceNow, each matched to its SAP delivery.'::INFO
FROM complaints;
SELECT count(*) FILTER (finding LIKE 'late: carrier%')::METRIC, 'Late because of the carrier'::LABEL,
       'Delivered after goods issue plus the route''s transit days, with the goods issue on time.'::INFO
FROM complaints;
SELECT count(*) FILTER (finding = 'on time per SAP')::METRIC, 'Disproved by SAP, resolved'::LABEL FROM complaints;
SELECT penalties_caused_eur::MONEY, 'Penalties caused by Łyczek, 12 weeks'::LABEL, '>10000:bad; >3000:warn; good'::THRESHOLDS,
       'Contract penalties (ZFFD_SLA) of deliveries Łyczek alone made late, last twelve weeks, road routes.'::INFO
FROM carrier_risk WHERE carrier_name LIKE 'Łyczek%';
SELECT sum(saving_eur_quarter) FILTER (selected)::MONEY, 'Saving next quarter if signed off'::LABEL,
       'Penalties and freight saved over 13 weeks by the flows the knapsack moves.'::INFO
FROM flows;
SELECT 1::ENDGROUP;

SELECT 12::COL; SELECT 230::HEIGHT;
SELECT stage::DIAGRAM, title::LABEL, n::COMPACT, status::BADGE,
       (SELECT list(e) FROM (VALUES
           ({'from': 'sn', 'to': 'sap', 'value': 40, 'style': 'flow'}),
           ({'from': 'sap', 'to': 'rank', 'value': 36, 'style': 'flow'}),
           ({'from': 'rank', 'to': 'forecast', 'value': 4, 'style': 'solid'}),
           ({'from': 'forecast', 'to': 'optimize', 'value': 3, 'style': 'solid'}),
           ({'from': 'optimize', 'to': 'problem', 'value': 18, 'style': 'flow'}),
           ({'from': 'problem', 'to': 'sn', 'value': 17, 'style': 'dashed'})) t(e))::EDGES,
       CASE stage WHEN 'sap' THEN 'SAP proves 23 complaints against the carrier and disproves 3'
                  WHEN 'optimize' THEN '18 customer flows are worth moving to Kašpar'
                  WHEN 'problem' THEN 'Two problems wait for sign-off, with 17 incidents as evidence' END::STORY,
       'From the complaint in ServiceNow to a decision in ServiceNow'::TITLE
FROM (VALUES
    (1, 'sn', 'ServiceNow incidents', 40, 'ok'),
    (2, 'sap', 'SAP check (OData + RFC)', 39, 'ok'),
    (3, 'rank', 'Carriers in euros', 4, 'alarm'),
    (4, 'forecast', 'Volume, next 13 weeks', 2326, 'ok'),
    (5, 'optimize', 'Knapsack: flows to move', 18, 'ok'),
    (6, 'problem', 'Problems to sign off', 2, 'warn')) t(seq, stage, title, n, status)
ORDER BY seq;

SELECT 6::COL; SELECT 300::HEIGHT;
SELECT s.carrier::XAXIS, coalesce(r.penalty_per_freight_eur, 0) * 100::BARCHART, 'percent'::YFORMAT, ''::DATALABELS,
       CASE WHEN coalesce(r.penalty_per_freight_eur, 0) > 0.1 THEN 'penalties above 10 % of freight' ELSE 'below 10 %' END::CATEGORY,
       'penalties above 10 % of freight:bad; below 10 %:#adb5bd'::COLORS, 'none'::LEGEND,
       'Łyczek pays 13 cents in penalties per euro of freight'::TITLE,
       'Penalties caused per euro of freight paid, last 12 weeks'::SUBTITLE
FROM carrier_risk r JOIN carrier_short s USING (carrier_name)
ORDER BY 2 DESC;

SELECT 6::COL; SELECT 300::HEIGHT;
SELECT route || ' → ' || split_part(to_carrier_name, ' ', 1) || ' (' || problem || ')'::XAXIS,
       sum(saving_eur_quarter)::BARCHART, '€'::YFORMAT, ''::DATALABELS, 1::FLIP,
       'EU0002 carries 87 % of the saving'::TITLE,
       'Penalties and freight saved next quarter, per proposed change'::SUBTITLE
FROM flows WHERE selected GROUP BY ALL ORDER BY 2 DESC;

-- ───────────────────────────────────────────── Complaints
SELECT 'Complaints'::TAB;

SELECT 12::COL; SELECT 250::HEIGHT;
SELECT 'finding'::SELECT_AS;
SELECT finding::XAXIS, count(*)::BARCHART, ''::DATALABELS, 1::FLIP,
       finding::CATEGORY,   -- what a click sets, and what the table below filters by
       'late: carrier:bad; late: carrier and dispatch:bad; damage claim against carrier:warn; on time per SAP:good; late: dispatched late:#adb5bd; no reference:#adb5bd'::COLORS,
       'none'::LEGEND,
       '23 of 40 complaints are the carrier''s fault'::TITLE, 'Click a bar to list its complaints'::SUBTITLE
FROM complaints GROUP BY ALL ORDER BY 2 DESC;

SELECT 12::COL;
SELECT 'days_late > 3'::FLAG;
SELECT 'Penalty: sum; days_late: none; Carrier delay: none'::TOTALS;
SELECT number AS "Incident" ::TABLE, customer_name AS "Customer", tier AS "Tier" ::BADGE, delivery AS "Delivery number",
       route AS "Route", split_part(carrier_name, ' ', 1) AS "Carrier", days_late, carrier_delay_days AS "Carrier delay",
       penalty_eur AS "Penalty" ::MONEY, finding AS "SAP finding" ::BADGE, problem AS "Problem",
       CASE WHEN getvariable('finding') IN ('', NULL) THEN 'All 40 complaints' ELSE 'Complaints: ' || getvariable('finding') END::TITLE
FROM complaints
WHERE COALESCE(getvariable('finding'), '') IN ('', finding)
ORDER BY penalty_eur DESC NULLS LAST, days_late DESC NULLS LAST;

-- ───────────────────────────────────────────── Carriers
SELECT 'Carriers'::TAB;

SELECT 12::COL; SELECT 330::HEIGHT;
WITH w AS (
    SELECT week, CASE WHEN carrier_name LIKE 'Łyczek%' THEN 'Łyczek' ELSE 'Röhricht, Kašpar, Hendriks' END AS carrier,
           sum(deliveries) AS n, sum(carrier_late) AS late
    FROM carrier_week GROUP BY ALL
), r AS (
    SELECT week, carrier,
           sum(late) OVER (PARTITION BY carrier ORDER BY week RANGE BETWEEN INTERVAL 21 DAY PRECEDING AND CURRENT ROW) AS late4,
           sum(n) OVER (PARTITION BY carrier ORDER BY week RANGE BETWEEN INTERVAL 21 DAY PRECEDING AND CURRENT ROW) AS n4
    FROM w
)
SELECT week::XAXIS, carrier::CATEGORY, 100.0 * late4 / n4::LINECHART, 'percent'::YFORMAT,
       CASE WHEN week = DATE '2026-09-07' AND carrier = 'Łyczek' THEN DATE '2026-09-07' END::XLINE,
       CASE WHEN week = DATE '2026-09-07' AND carrier = 'Łyczek' THEN 'DE0001 moves to Röhricht' END::XLINE_LABEL,
       '{series}: {y:.1f} % late (4 weeks to {x:%d %b %Y})'::TOOLTIP_FORMAT, 'series'::HOVER_FOCUS, 'bottom'::LEGEND,
       'Łyczek is late on four of ten loads, month after month'::TITLE,
       'Carrier-late share of the road routes, rolling four weeks, by goods issue week'::SUBTITLE
FROM r WHERE n4 >= 10 ORDER BY week, carrier;

SELECT 6::COL; SELECT 320::HEIGHT;
WITH w AS (
    SELECT week, CASE WHEN route = 'DE0001' THEN 'DE0001 (changed carrier)' ELSE 'EU0002, EU0003 (kept)' END AS routes,
           sum(deliveries) AS n, sum(carrier_late) AS late
    FROM carrier_week WHERE week >= DATE '2026-03-09' GROUP BY ALL
), r AS (
    SELECT week, routes,
           sum(late) OVER (PARTITION BY routes ORDER BY week RANGE BETWEEN INTERVAL 21 DAY PRECEDING AND CURRENT ROW) AS late4,
           sum(n) OVER (PARTITION BY routes ORDER BY week RANGE BETWEEN INTERVAL 21 DAY PRECEDING AND CURRENT ROW) AS n4
    FROM w
)
SELECT week::XAXIS, routes::CATEGORY, 100.0 * late4 / n4::LINECHART, 'percent'::YFORMAT,
       CASE WHEN week = DATE '2026-09-07' AND routes LIKE 'DE%' THEN DATE '2026-09-07' END::XBAND_FROM,
       CASE WHEN week = DATE '2026-09-07' AND routes LIKE 'DE%' THEN DATE '2026-11-02' END::XBAND_TO,
       CASE WHEN week = DATE '2026-09-07' AND routes LIKE 'DE%' THEN 'after the change' END::XBAND_LABEL,
       'bottom'::LEGEND,
       'Changing the carrier cut DE0001''s late share from 31 % to 7 %'::TITLE,
       'The routes that kept Łyczek stayed near 30 %'::SUBTITLE
FROM r ORDER BY week, routes;

SELECT 6::COL; SELECT 320::HEIGHT;
SELECT 'none'::TOOLBAR;
SELECT 'Late share, 26 weeks: <5:good; <20:warn; bad'::THRESHOLDS;
SELECT split_part(r.carrier_name, ' ', 1) AS "Carrier" ::TABLE, r.deliveries AS "Deliveries",
       round(100 * l.late_share, 1) AS "Late share, 26 weeks" ::PERCENT, r.freight_eur AS "Freight" ::MONEY,
       coalesce(r.penalties_caused_eur, 0) AS "Penalties caused" ::MONEY,
       r.confirmed_late AS "Confirmed late", r.damage_claims AS "Damage claims",
       'What each carrier costs, last 12 weeks'::TITLE,
       'Late share over 26 weeks, as used for planning'::SUBTITLE
FROM carrier_risk r JOIN carrier_late_rate l USING (carrier)
ORDER BY "Penalties caused" DESC;

-- ───────────────────────────────────────────── Forecast
SELECT 'Forecast'::TAB;

SELECT route AS route ::BUTTONS, 'Route'::LABEL FROM (VALUES ('EU0002'), ('DE0001'), ('EU0003')) t(route);

SELECT 12::COL; SELECT 360::HEIGHT;
SELECT week::XAXIS, series::CATEGORY, deliveries::LINECHART, deliveries_low::BAND_LOWER, deliveries_high::BAND_UPPER,
       (SELECT cut_week FROM run)::XLINE, 'reveal'::ANIMATE,
       CASE WHEN series = 'Forecast' THEN 'flow' END::LINESTYLE,
       '{series}: {y:.0f} deliveries in the week of {x:%d %b %Y}'::TOOLTIP_FORMAT,
       'Route ' || getvariable('route') || ': ' || (SELECT round(sum(deliveries))::BIGINT FROM volume
           WHERE route = getvariable('route') AND series = 'Forecast') || ' deliveries in the next 13 weeks'::TITLE,
       'Deliveries per week by goods issue; AutoETS forecast with its 90 % interval'::SUBTITLE
FROM volume
WHERE route = getvariable('route') AND week >= DATE '2026-01-12'
ORDER BY week, series;

SELECT 6::COL; SELECT 250::HEIGHT;
SELECT route::XAXIS, 100 * wape_autoets AS "AutoETS" ::BARCHART, 100 * wape_last_13_mean AS "Mean of last 13 weeks" ::BARCHART,
       'percent'::YFORMAT, ''::DATALABELS,
       'The forecast beats the 13-week mean on every route'::TITLE,
       'Error on the 13 held-out weeks (WAPE, lower is better)'::SUBTITLE
FROM volume_check ORDER BY route;

SELECT 6::COL; SELECT 250::HEIGHT;
SELECT split_part(carrier_name, ' ', 1)::XAXIS, 100 * late_share::BARCHART, 'percent'::YFORMAT, ''::DATALABELS,
       CASE WHEN late_share > 0.2 THEN 'unreliable' ELSE 'reliable' END::CATEGORY,
       'unreliable:bad; reliable:good'::COLORS, 'none'::LEGEND,
       late_26w AS "Late" ::TOOLTIP, deliveries_26w AS "Deliveries" ::TOOLTIP,
       '{x}: {y:.1f} % ({Late} of {Deliveries} deliveries)'::TOOLTIP_FORMAT,
       'Late shares for planning: counted over 26 weeks, not forecast'::TITLE,
       'Lateness comes in bursts; a weekly model settles on the last weeks'::SUBTITLE
FROM carrier_late_rate ORDER BY late_share DESC;

-- ───────────────────────────────────────────── Next quarter
SELECT 'Next quarter'::TAB;

SELECT 'The proposal (knapsack over customer flows)'::GROUP;
SELECT count(*) FILTER (selected)::METRIC, ('Flows moved, of ' || count(*) || ' Łyczek carries')::LABEL FROM flows;
SELECT round(sum(per_week) FILTER (selected), 1)::METRIC, 'Deliveries per week moved'::LABEL FROM flows;
SELECT round(sum(spare_per_week) FILTER (NOT unreliable), 1)::METRIC, 'Spare capacity per week'::LABEL,
       '90th-percentile week of the last 52, minus the load each reliable carrier carries now.'::INFO
FROM carrier_capacity;
SELECT sum(saving_eur_quarter) FILTER (selected)::MONEY, 'Saving over 13 weeks'::LABEL FROM flows;
SELECT 1::ENDGROUP;

SELECT 6::COL; SELECT 360::HEIGHT;
WITH moved AS (
    SELECT carrier AS c, -sum(per_week) AS d FROM flows WHERE selected GROUP BY ALL
    UNION ALL SELECT to_carrier, sum(per_week) FROM flows WHERE selected GROUP BY ALL
), cap AS (
    SELECT c.carrier, split_part(c.carrier_name, ' ', 1) AS name, c.capacity_per_week, c.load_per_week,
           coalesce(sum(m.d), 0) AS delta
    FROM carrier_capacity c LEFT JOIN moved m ON m.c = c.carrier GROUP BY ALL
)
SELECT name::XAXIS, part::CATEGORY, v::BARCHART_STACKED, 1::FLIP,
       'Spare:#e9ecef; Moved in:#1a9988; Moved out:#dc3545; Today''s load:#6c757d'::COLORS, 'bottom'::LEGEND,
       '{series}: {y:.1f} deliveries per week'::TOOLTIP_FORMAT,
       'Kašpar takes 23 deliveries a week; Röhricht has no room left'::TITLE,
       'Deliveries per week against each carrier''s proven capacity'::SUBTITLE
FROM (
    SELECT 1 AS o, name, 'Today''s load' AS part, load_per_week - greatest(-delta, 0) AS v, capacity_per_week AS cap FROM cap
    UNION ALL SELECT 2, name, 'Moved out', greatest(-delta, 0), capacity_per_week FROM cap
    UNION ALL SELECT 3, name, 'Moved in', greatest(delta, 0), capacity_per_week FROM cap
    UNION ALL SELECT 4, name, 'Spare', greatest(capacity_per_week - load_per_week - greatest(delta, 0), 0), capacity_per_week FROM cap
)
ORDER BY o, cap DESC;

SELECT 6::COL; SELECT 360::HEIGHT;
SELECT per_week::XAXIS, saving_eur_quarter::SCATTER,
       CASE WHEN selected THEN 'moves to Kašpar' WHEN tier IS NULL THEN 'stays: no contract'
            ELSE 'stays: saving too small' END::CATEGORY,
       'moves to Kašpar:#1a9988; stays: no contract:#adb5bd; stays: saving too small:#e6a100'::COLORS,
       customer_name::LABEL, 4::LABEL_TOP, saving_eur_quarter::RANK, 0::REFLINE, '€'::YFORMAT, 'bottom'::LEGEND,
       customer_name AS "Customer" ::TOOLTIP, route AS "Route" ::TOOLTIP,
       '{Customer} ({Route}): {y:€} over the quarter, {x:.1f} deliveries a week'::TOOLTIP_FORMAT, 'single'::TOOLTIP_MODE,
       'Only flows with a contract penalty pay for the move'::TITLE,
       'Each dot is a customer flow Łyczek carries today'::SUBTITLE
FROM flows ORDER BY saving_eur_quarter DESC;

SELECT 12::COL;
SELECT 'Deliveries per week: sum; Saving next quarter: sum'::TOTALS;
SELECT 'Saving next quarter: top 3'::HIGHLIGHT;
SELECT customer_name AS "Customer" ::TABLE, tier AS "Tier" ::BADGE, route AS "Route", per_week AS "Deliveries per week",
       saving_eur_quarter AS "Saving next quarter" ::MONEY, split_part(to_carrier_name, ' ', 1) AS "New carrier",
       problem AS "Sign off in",
       'The 18 flows to move, by saving'::TITLE
FROM flows WHERE selected ORDER BY saving_eur_quarter DESC;

-- ───────────────────────────────────────────── This week's truck
SELECT 'This week''s truck'::TAB;

SELECT v AS strategy ::BUTTONS, l::OPTION_LABEL, 'Who rides on the free 12 t truck?'::LABEL
FROM (VALUES (1, 'penalties', 'Avoid penalties'), (2, 'loyalty', 'Best customers first'),
             (3, 'profit', 'Most goods value'), (4, 'equal fill', 'Equal fill')) t(o, v, l)
ORDER BY o;

SELECT 'On the truck with this strategy'::GROUP;
SELECT count(*)::METRIC, ('Deliveries, of ' || (SELECT count(*) FROM open_deliveries) || ' open')::LABEL
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'));
SELECT count(DISTINCT customer)::METRIC, 'Customers'::LABEL
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'));
SELECT sum(penalty_avoided_eur)::MONEY, 'Penalties avoided'::LABEL,
       'Expected: (Łyczek''s late share − Kašpar''s) × the customer''s average penalty per late delivery.'::INFO
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'));
SELECT sum(value_eur)::MONEY, 'Goods value on the truck'::LABEL
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'));
SELECT count(*) FILTER (tier IN ('PLAT', 'GOLD'))::METRIC, 'For platinum or gold customers'::LABEL
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'));
SELECT 1::ENDGROUP;

SELECT 6::COL; SELECT 300::HEIGHT;
SELECT s.label::XAXIS, coalesce(sum(o.penalty_avoided_eur), 0)::BARCHART, '€'::YFORMAT, ''::DATALABELS,
       CASE WHEN s.v = getvariable('strategy') THEN 'chosen' ELSE 'other' END::CATEGORY,
       'chosen:#fff100; other:#dee2e6'::COLORS, 'none'::LEGEND, 'tween'::TRANSITION,
       'Avoiding penalties saves 3.7 times what the profit view does'::TITLE,
       'Penalties avoided by each strategy on the same truck'::SUBTITLE
FROM (VALUES ('penalties', 'Avoid penalties'), ('loyalty', 'Best customers first'), ('profit', 'Most goods value'),
             ('equal fill', 'Equal fill')) s(v, label)
LEFT JOIN open_deliveries o ON list_contains(o.strategies, s.v)
GROUP BY ALL ORDER BY 2 DESC;

SELECT 6::COL; SELECT 300::HEIGHT;
SELECT s.label::XAXIS, count(o.delivery) FILTER (o.tier IN ('PLAT', 'GOLD'))::BARCHART, ''::DATALABELS,
       CASE WHEN s.v = getvariable('strategy') THEN 'chosen' ELSE 'other' END::CATEGORY,
       'chosen:#fff100; other:#dee2e6'::COLORS, 'none'::LEGEND, 'tween'::TRANSITION,
       'The profit view leaves the best customers behind'::TITLE,
       'Deliveries for platinum or gold customers on the truck'::SUBTITLE
FROM (VALUES ('penalties', 'Avoid penalties'), ('loyalty', 'Best customers first'), ('profit', 'Most goods value'),
             ('equal fill', 'Equal fill')) s(v, label)
LEFT JOIN open_deliveries o ON list_contains(o.strategies, s.v)
GROUP BY ALL ORDER BY 2 DESC;

SELECT 12::COL;
SELECT 'Weight (kg): sum; Goods value: sum; Penalty avoided: sum'::TOTALS;
SELECT delivery AS "Delivery number" ::TABLE, customer_name AS "Customer", tier AS "Tier" ::BADGE, route AS "Route",
       requested AS "Requested", round(weight_kg)::BIGINT AS "Weight (kg)", value_eur AS "Goods value" ::MONEY,
       penalty_avoided_eur AS "Penalty avoided" ::MONEY,
       'The deliveries on the truck'::TITLE
FROM open_deliveries WHERE list_contains(strategies, getvariable('strategy'))
ORDER BY penalty_avoided_eur DESC, value_eur DESC;
