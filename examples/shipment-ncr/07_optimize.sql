-- 07_optimize.sql: two decisions, both knapsacks (anofox_optimize). Local only.
--   A. next quarter: which customer flows (customer x route) move from the unreliable carrier to the spare capacity
--      of the reliable ones? Value: the penalties and freight saved over 13 weeks. Weight: deliveries per week.
--   B. this week: one reliable truck is free. Which open deliveries ride on it? Four strategies side by side
--      (profit, penalties, loyalty, equal fill); the planner decides.

-- the planner's inputs, kept in a table: every step runs in a DuckDB process of its own
CREATE OR REPLACE TABLE planner_input AS
SELECT 0.2 AS unreliable_share,  -- a carrier late more often than this loses flows
       12000 AS spare_truck_kg;  -- B: free load on a reliable carrier's truck this week
SET VARIABLE unreliable_share = (SELECT unreliable_share FROM planner_input);
SET VARIABLE spare_truck_kg = (SELECT spare_truck_kg FROM planner_input);

-- freight per delivery: each shipment's freight split over its deliveries
CREATE OR REPLACE TABLE freight_rate AS
WITH per_shipment AS (
    SELECT s.shipment, sum(f.freight_eur) / any_value(n.deliveries) AS eur_per_delivery
    FROM sap_freight f
    JOIN (SELECT DISTINCT shipment FROM sap_shipment) s USING (shipment)
    JOIN (SELECT shipment, count(*) AS deliveries FROM sap_shipment GROUP BY shipment) n USING (shipment)
    GROUP BY s.shipment
)
SELECT d.route, d.carrier, avg(p.eur_per_delivery) AS eur_per_delivery
FROM delivery_fact d JOIN per_shipment p USING (shipment)
WHERE d.route IN ('DE0001', 'EU0002', 'EU0003')
GROUP BY ALL;

-- what a late delivery costs at a customer: its average contract penalty when the carrier alone made it late
-- (last 52 weeks; customers without such a delivery get their route's average)
CREATE OR REPLACE TABLE penalty_if_late AS
WITH c AS (
    SELECT customer, route, avg(penalty_eur) AS eur, count(*) AS n
    FROM delivery_fact
    WHERE carrier_late AND NOT dispatched_late AND goods_issue >= (SELECT today - 364 FROM anchor)
    GROUP BY ALL
), r AS (SELECT route, avg(eur) AS eur FROM c GROUP BY route)
SELECT f.customer, f.route, coalesce(c.eur, r.eur, 0) AS eur
FROM (SELECT DISTINCT customer, route FROM delivery_fact) f
LEFT JOIN c USING (customer, route) LEFT JOIN r USING (route);

-- weekly capacity a carrier has shown (90th percentile of its weeks in the last 52) and the load it carries now
-- (its share of each route in the last 13 weeks, on the forecast volume)
CREATE OR REPLACE TABLE carrier_capacity AS
WITH weeks AS (
    SELECT carrier, date_trunc('week', goods_issue) AS week, count(*) AS n
    FROM delivery_fact
    WHERE route IN ('DE0001', 'EU0002', 'EU0003') AND goods_issue >= (SELECT today - 364 FROM anchor)
    GROUP BY ALL
), share AS (
    SELECT route, carrier, count(*) / sum(count(*)) OVER (PARTITION BY route) AS share
    FROM delivery_fact
    WHERE route IN ('DE0001', 'EU0002', 'EU0003') AND goods_issue >= (SELECT week - 91 FROM cut) AND goods_issue < (SELECT week FROM cut)
    GROUP BY route, carrier
), load AS (
    SELECT s.carrier, sum(s.share * v.per_week) AS per_week
    FROM share s JOIN (SELECT route, avg(deliveries) AS per_week FROM volume_forecast GROUP BY route) v USING (route)
    GROUP BY s.carrier
)
SELECT w.carrier, ca.carrier_name, quantile_cont(w.n, 0.9) AS capacity_per_week, round(l.per_week, 1) AS load_per_week,
       greatest(quantile_cont(w.n, 0.9) - l.per_week, 0) AS spare_per_week, r.late_share,
       r.late_share > getvariable('unreliable_share') AS unreliable
FROM weeks w JOIN load l USING (carrier) JOIN carrier_late_rate r USING (carrier) JOIN sap_carrier ca USING (carrier)
GROUP BY w.carrier, ca.carrier_name, l.per_week, r.late_share;

-- A. the flows the unreliable carrier carries now, scaled to the forecast, and what moving each one saves
--    (the receiving carriers as one pool: their late share and freight weighted by spare capacity)
CREATE OR REPLACE TABLE flow AS
WITH pool AS (
    SELECT sum(late_share * spare_per_week) / sum(spare_per_week) AS late_share FROM carrier_capacity
    WHERE NOT unreliable AND spare_per_week > 0
), pool_freight AS (
    SELECT f.route, sum(f.eur_per_delivery * c.spare_per_week) / sum(c.spare_per_week) AS eur_per_delivery
    FROM freight_rate f JOIN carrier_capacity c USING (carrier)
    WHERE NOT c.unreliable AND c.spare_per_week > 0 GROUP BY f.route
), recent AS (
    SELECT d.customer, d.route, d.carrier, count(*) / 13 AS per_week
    FROM delivery_fact d JOIN carrier_capacity c USING (carrier)
    WHERE c.unreliable AND d.route IN ('DE0001', 'EU0002', 'EU0003')
      AND d.goods_issue >= (SELECT week - 91 FROM cut) AND d.goods_issue < (SELECT week FROM cut)
    GROUP BY ALL
), scale AS (
    SELECT v.route, avg(v.deliveries) / (SELECT count(*) / 13 FROM delivery_fact d
        WHERE d.route = v.route AND d.goods_issue >= (SELECT week - 91 FROM cut) AND d.goods_issue < (SELECT week FROM cut)) AS factor
    FROM volume_forecast v GROUP BY v.route
)
SELECT r.customer || '/' || r.route AS flow_id, r.customer, cu.customer_name, ct.tier, r.route, r.carrier,
       round(r.per_week * s.factor, 2) AS per_week,
       round(13 * r.per_week * s.factor * (
             (cc.late_share - (SELECT late_share FROM pool)) * p.eur
           + (fr.eur_per_delivery - pf.eur_per_delivery)), 0) AS saving_eur_quarter
FROM recent r
JOIN scale s USING (route)
JOIN carrier_capacity cc USING (carrier)
JOIN penalty_if_late p USING (customer, route)
JOIN freight_rate fr USING (route, carrier)
JOIN pool_freight pf USING (route)
JOIN sap_customer cu USING (customer)
LEFT JOIN sap_contract ct USING (customer);

SET VARIABLE spare_per_week = (SELECT sum(spare_per_week) FROM carrier_capacity WHERE NOT unreliable);

-- a table function takes no subquery: the knapsack's input is a table of its own
CREATE OR REPLACE TABLE flow_input AS
SELECT 'quarter' AS plan, flow_id, saving_eur_quarter, per_week FROM flow WHERE saving_eur_quarter > 0;

CREATE OR REPLACE TABLE flow_knapsack AS
SELECT * FROM opt_knapsack_by('flow_input', 'flow_id', 'saving_eur_quarter', 'per_week', getvariable('spare_per_week'), 'plan');

CREATE OR REPLACE TABLE flow_plan AS
SELECT f.*, coalesce(k.selected, false) AS selected
FROM flow f LEFT JOIN flow_knapsack k ON k.item = f.flow_id;

-- the moved flows go to the reliable carriers, the one with most spare capacity first
CREATE OR REPLACE TABLE flow_move AS
WITH moved AS (
    SELECT *, sum(per_week) OVER (ORDER BY saving_eur_quarter DESC, flow_id ROWS UNBOUNDED PRECEDING) AS upto
    FROM flow_plan WHERE selected
), receiver AS (
    SELECT carrier, carrier_name, spare_per_week,
           sum(spare_per_week) OVER (ORDER BY spare_per_week DESC, carrier ROWS UNBOUNDED PRECEDING) AS upto
    FROM carrier_capacity WHERE NOT unreliable AND spare_per_week > 0
)
SELECT m.flow_id, m.customer, m.customer_name, m.tier, m.route, m.carrier AS from_carrier, m.per_week,
       m.saving_eur_quarter,
       (SELECT min_by(r.carrier, r.upto) FROM receiver r WHERE r.upto >= m.upto - 1e-9) AS to_carrier
FROM moved m;

.mode box
SELECT carrier_name, round(capacity_per_week) AS capacity_per_week, load_per_week, round(spare_per_week, 1) AS spare_per_week,
       late_share, unreliable
FROM carrier_capacity ORDER BY late_share DESC;

SELECT count(*) AS flows_with_unreliable_carrier, round(sum(per_week), 1) AS deliveries_per_week,
       count(*) FILTER (selected) AS flows_moved, round(sum(per_week) FILTER (selected), 1) AS moved_per_week,
       round(sum(saving_eur_quarter) FILTER (selected)) AS saving_eur_quarter,
       round(getvariable('spare_per_week'), 1) AS spare_per_week
FROM flow_plan;

SELECT m.route, ca.carrier_name AS to_carrier, count(*) AS flows, round(sum(m.per_week), 1) AS per_week,
       round(sum(m.saving_eur_quarter)) AS saving_eur_quarter
FROM flow_move m JOIN sap_carrier ca ON ca.carrier = m.to_carrier
GROUP BY ALL ORDER BY saving_eur_quarter DESC;

-- B. this week's open deliveries (no goods issue yet) of the flows the unreliable carrier carries: the quarter's
--    plan starts next week, this week they all still go with it unless they get the free truck
CREATE OR REPLACE TABLE open_delivery AS
SELECT d.delivery, d.customer, cu.customer_name, ct.tier, d.route, d.weight_kg::DOUBLE AS weight_kg,
       i.requested, i.value_eur,
       round(((SELECT late_share FROM carrier_capacity WHERE unreliable ORDER BY late_share DESC LIMIT 1)
              - (SELECT min(late_share) FROM carrier_capacity WHERE NOT unreliable)) * p.eur, 2) AS penalty_avoided_eur,
       CASE ct.tier WHEN 'PLAT' THEN 3 WHEN 'GOLD' THEN 2 WHEN 'SILV' THEN 1 ELSE 0 END AS loyalty
FROM sap_delivery d
JOIN (SELECT delivery, min(requested) AS requested, sum(value_eur) AS value_eur FROM delivery_item_fact GROUP BY delivery) i USING (delivery)
JOIN sap_customer cu USING (customer)
LEFT JOIN sap_contract ct USING (customer)
JOIN penalty_if_late p USING (customer, route)
WHERE d.goods_issue IS NULL AND d.weight_kg > 0
  AND (d.customer || '/' || d.route) IN (SELECT flow_id FROM flow);

CREATE OR REPLACE TABLE strategy_input AS
SELECT 'profit' AS strategy, delivery, value_eur AS score, weight_kg FROM open_delivery UNION ALL
SELECT 'penalties', delivery, penalty_avoided_eur, weight_kg FROM open_delivery UNION ALL
SELECT 'loyalty', delivery, loyalty + 0.001, weight_kg FROM open_delivery;

CREATE OR REPLACE TABLE truck_choice AS
SELECT strategy, item AS delivery
FROM opt_knapsack_by('strategy_input', 'delivery', 'score', 'weight_kg', getvariable('spare_truck_kg'), 'strategy')
WHERE selected
UNION ALL
-- equal fill: every customer in turn, earliest requested date first, while the truck has room
SELECT 'equal fill', delivery FROM (
    SELECT delivery, sum(weight_kg) OVER (ORDER BY turn, requested, delivery ROWS UNBOUNDED PRECEDING) AS load
    FROM (SELECT *, row_number() OVER (PARTITION BY customer ORDER BY requested, delivery) AS turn FROM open_delivery))
WHERE load <= getvariable('spare_truck_kg');

SELECT (SELECT count(*) FROM open_delivery) AS open_deliveries, round((SELECT sum(weight_kg) FROM open_delivery)) AS open_kg,
       getvariable('spare_truck_kg') AS truck_kg;

SELECT t.strategy, count(*) AS deliveries, count(DISTINCT o.customer) AS customers, round(sum(o.weight_kg)) AS kg,
       round(sum(o.value_eur)) AS value_eur, round(sum(o.penalty_avoided_eur)) AS penalty_avoided_eur,
       count(*) FILTER (o.tier IN ('PLAT', 'GOLD')) AS plat_gold
FROM truck_choice t JOIN open_delivery o USING (delivery)
GROUP BY t.strategy ORDER BY penalty_avoided_eur DESC;
