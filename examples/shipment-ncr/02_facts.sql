-- 02_facts.sql: one row per delivered outbound delivery with what SAP knows about its delay. Local only.
--   customer_late   proof of delivery after the date the customer asked for (schedule line 1)
--   carrier_late    proof of delivery after goods issue plus the route's transit days: the carrier lost time
--   dispatched_late goods issue too late to make the requested date even with an on-time carrier: the plant lost time
--   penalty_eur     the contract penalty (ZFFD_SLA): per unit and started week beyond the grace days,
--                   capped at the contract's share of the item value

CREATE OR REPLACE TABLE delivery_item_fact AS
SELECT di.delivery, di.item, di.sales_order, di.order_item, di.qty, oi.requested, oi.ordered_qty,
       oi.net_value * di.qty / nullif(oi.ordered_qty, 0) AS value_eur
FROM sap_delivery_item di
JOIN sap_order_item oi USING (sales_order, order_item);

CREATE OR REPLACE TABLE delivery_fact AS
WITH items AS (
    SELECT f.delivery, min(f.requested) AS requested, sum(f.qty) AS qty, sum(f.value_eur) AS value_eur,
           any_value(f.sales_order) AS sales_order,
           -- penalty per item: started weeks beyond the grace days x units x rate, capped
           sum(CASE WHEN c.customer IS NOT NULL AND d.pod - f.requested - c.grace_days > 0
                    THEN least(f.qty * ceil((d.pod - f.requested - c.grace_days) / 7) * c.penalty_per_week,
                               f.value_eur * c.penalty_cap_pct / 100)
                    ELSE 0 END) AS penalty_eur
    FROM delivery_item_fact f
    JOIN sap_delivery d USING (delivery)
    LEFT JOIN sap_contract c ON c.customer = d.customer AND f.requested BETWEEN c.valid_from AND c.valid_to
    GROUP BY f.delivery
)
SELECT d.delivery, i.sales_order, d.customer, cu.customer_name, c.tier, d.route, r.transit_days,
       s.shipment, s.carrier, ca.carrier_name, d.goods_issue, d.pod, i.requested, i.qty, i.value_eur, d.weight_kg,
       d.pod > i.requested AS customer_late,
       d.pod > d.goods_issue + r.transit_days AS carrier_late,
       d.goods_issue + r.transit_days > i.requested AS dispatched_late,
       d.pod - i.requested AS days_late,
       d.pod - d.goods_issue - r.transit_days AS carrier_delay_days,
       round(i.penalty_eur, 2) AS penalty_eur
FROM sap_delivery d
JOIN items i USING (delivery)
JOIN sap_route r USING (route)
LEFT JOIN sap_shipment s USING (delivery)
LEFT JOIN sap_carrier ca USING (carrier)
LEFT JOIN sap_customer cu USING (customer)
LEFT JOIN sap_contract c ON c.customer = d.customer AND i.requested BETWEEN c.valid_from AND c.valid_to
WHERE d.pod IS NOT NULL;

-- the data's "today": the last proof of delivery
CREATE OR REPLACE TABLE anchor AS SELECT max(pod) AS today FROM delivery_fact;

SELECT (SELECT today FROM anchor) AS today, count(*) AS delivered, count(*) FILTER (customer_late) AS late_for_customer,
       count(*) FILTER (carrier_late) AS carrier_late, count(*) FILTER (dispatched_late) AS dispatched_late,
       round(sum(penalty_eur)) AS penalties_eur
FROM delivery_fact;

SELECT route, carrier_name, count(*) AS deliveries,
       round(avg(carrier_late::INT), 2) AS carrier_late_share, round(sum(penalty_eur)) AS penalties_eur
FROM delivery_fact WHERE pod > (SELECT today - 84 FROM anchor)
GROUP BY ALL HAVING count(*) >= 20 ORDER BY route, deliveries DESC;
