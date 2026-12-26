-- 06_forecast.sql: what will the next quarter (13 weeks) bring? Local only.
--   1. deliveries per road route and week (anofox_forecast AutoETS), checked on the 13 weeks before the cut
--      (WAPE: absolute errors over actual deliveries, summed over the weeks)
--   2. each carrier's late share, counted over the last 26 weeks (see below why it is not forecast)
--   3. the natural experiment: DE0001 changed its carrier 13 weeks before the cut; what did it do?

-- weeks by goods issue; the cut is the week of the data's today (anchor): only weeks before it are complete
CREATE OR REPLACE TABLE cut AS
SELECT date_trunc('week', today)::DATE AS week FROM anchor;

CREATE OR REPLACE TABLE route_week AS
SELECT d.route, date_trunc('week', d.goods_issue)::DATE AS week, count(*)::DOUBLE AS deliveries
FROM sap_delivery d
WHERE d.route IN ('DE0001', 'EU0002', 'EU0003') AND d.goods_issue IS NOT NULL
  AND date_trunc('week', d.goods_issue) < (SELECT week FROM cut)
GROUP BY ALL;

-- 1a. check: train without the last 13 weeks, forecast them, compare with what happened
CREATE OR REPLACE TABLE volume_check AS
WITH train AS (SELECT * FROM route_week WHERE week < (SELECT week - 91 FROM cut)),
     fc AS (SELECT * FROM ts_forecast_by(train, route, week, deliveries, 'AutoETS', 13, '1w', MAP{})),
     naive AS (SELECT route, avg(deliveries) AS last_13_mean FROM train
               WHERE week >= (SELECT week - 182 FROM cut) GROUP BY route)
SELECT a.route, round(sum(abs(fc.yhat - a.deliveries)) / sum(a.deliveries), 3) AS wape_autoets,
       round(sum(abs(n.last_13_mean - a.deliveries)) / sum(a.deliveries), 3) AS wape_last_13_mean
FROM route_week a
JOIN fc ON fc.route = a.route AND fc.week::DATE = a.week
JOIN naive n ON n.route = a.route
GROUP BY a.route;

-- 1b. the forecast for the next quarter, with its 90 % interval
CREATE OR REPLACE TABLE volume_forecast AS
SELECT route, week::DATE AS week, greatest(yhat, 0) AS deliveries, greatest(yhat_lower, 0) AS deliveries_low,
       greatest(yhat_upper, 0) AS deliveries_high
FROM ts_forecast_by(route_week, route, week, deliveries, 'AutoETS', 13, '1w', MAP{});

-- 2. late share per carrier on the road routes, not forecast but counted: weekly late shares come in bursts
--    (a carrier is on time for weeks, then a third of a week's loads are late), and a time-series model on them
--    settles on the last weeks' level. The share of the last 26 weeks, with one late and one on-time delivery
--    added, so that a small carrier does not look perfect by chance. The newest four weeks are left out: their late
--    deliveries are still on the road (no proof of delivery yet) and would make every carrier look better.
CREATE OR REPLACE TABLE carrier_late_rate AS
SELECT f.carrier, ca.carrier_name, count(*) AS deliveries_26w, count(*) FILTER (f.carrier_late) AS late_26w,
       round((count(*) FILTER (f.carrier_late) + 1) / (count(*) + 2), 3) AS late_share
FROM delivery_fact f
JOIN sap_carrier ca USING (carrier)
WHERE f.route IN ('DE0001', 'EU0002', 'EU0003')
  AND f.goods_issue >= (SELECT week - 210 FROM cut) AND f.goods_issue < (SELECT week - 28 FROM cut)
GROUP BY ALL;

.mode box
SELECT * FROM volume_check ORDER BY route;
SELECT route, round(sum(deliveries)) AS deliveries_next_13_weeks, round(max(deliveries_high)) AS peak_week_high
FROM volume_forecast GROUP BY route ORDER BY route;
SELECT carrier_name, deliveries_26w, late_26w, late_share FROM carrier_late_rate ORDER BY late_share DESC;

-- 3. DE0001 before and after its carrier change (the other road routes kept theirs)
SELECT CASE WHEN route = 'DE0001' THEN 'DE0001 (changed)' ELSE 'EU0002, EU0003 (kept)' END AS routes,
       round(avg(carrier_late::INT) FILTER (goods_issue < (SELECT week - 91 FROM cut)
                                            AND goods_issue >= (SELECT week - 273 FROM cut)), 3) AS late_26_weeks_before,
       round(avg(carrier_late::INT) FILTER (goods_issue >= (SELECT week - 91 FROM cut)
                                            AND goods_issue < (SELECT week - 28 FROM cut)), 3) AS late_after
FROM delivery_fact WHERE route IN ('DE0001', 'EU0002', 'EU0003')
GROUP BY ALL ORDER BY 1;
