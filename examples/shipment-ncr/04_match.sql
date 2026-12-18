-- 04_match.sql: read the complaints back from ServiceNow, find the SAP delivery each one is about, say what SAP
-- shows (finding) and write it to the incident as a work note. Complaints SAP disproves are resolved.

-- the open complaints, with the reference the customer gave: a delivery number or their purchase order
CREATE OR REPLACE TABLE ncr AS
SELECT number, sys_id, short_description, description,
       nullif(regexp_extract(description, '\b(008\d{7})\b', 1), '') AS delivery_ref,
       nullif(regexp_extract(description, 'purchase order ([A-Z0-9-]+)', 1), '') AS po_ref,
       CASE WHEN description ILIKE '%damaged%' THEN 'damage' ELSE 'late' END AS claim
FROM sn.incident
WHERE correlation_id = getvariable('tag') AND state.value NOT IN ('6', '7', '8');

-- a purchase order number leads to the order's deliveries; the latest proof of delivery is the one complained about
CREATE OR REPLACE TABLE ncr_match AS
SELECT n.*, f.* EXCLUDE (delivery), f.delivery
FROM ncr n
LEFT JOIN sap_order o ON o.customer_po = n.po_ref
LEFT JOIN delivery_fact f ON f.delivery = coalesce(n.delivery_ref,
    (SELECT max_by(x.delivery, x.pod) FROM delivery_fact x WHERE x.sales_order = o.sales_order));

CREATE OR REPLACE TABLE ncr_finding AS
SELECT *,
       CASE WHEN delivery IS NULL THEN 'no reference'
            WHEN claim = 'damage' THEN 'damage claim against carrier'
            WHEN NOT customer_late THEN 'on time per SAP'
            WHEN carrier_late AND NOT dispatched_late THEN 'late: carrier'
            WHEN dispatched_late AND NOT carrier_late THEN 'late: dispatched late'
            ELSE 'late: carrier and dispatch' END AS finding
FROM ncr_match;

-- the evidence, as a work note
CREATE OR REPLACE TABLE ncr_note AS
SELECT sys_id, number, finding,
       CASE WHEN delivery IS NULL THEN
              'SAP check: no delivery or purchase order number in the complaint. Ask the customer for one.'
            ELSE concat_ws(E'\n',
              'SAP check (' || finding || ')',
              'Delivery ' || delivery || ', order ' || sales_order || ', customer ' || customer || ' (' || coalesce(tier, 'no contract') || ')',
              'Requested ' || strftime(requested, '%d.%m.%Y') || ', goods issue ' || strftime(goods_issue, '%d.%m.%Y')
                || ', proof of delivery ' || strftime(pod, '%d.%m.%Y'),
              'Route ' || route || ' (' || transit_days || ' days transit), carrier ' || carrier_name || ', shipment ' || shipment,
              CASE WHEN customer_late THEN 'Late by ' || days_late || ' days; the carrier took ' || carrier_delay_days
                || ' days longer than the route allows.' END,
              CASE WHEN penalty_eur > 0 THEN 'Contract penalty due: EUR ' || penalty_eur
                   WHEN customer_late THEN 'No contract penalty: within the grace days.' END) END AS note
FROM ncr_finding;

UPDATE snw.incident i SET work_notes = n.note
FROM ncr_note n WHERE i.sys_id = n.sys_id;

-- what SAP disproves is resolved, with the reason
UPDATE snw.incident i
SET state = {'value': '6'}, close_code = {'value': 'Resolved – Fixed Without Action'},
    close_notes = 'Delivered on time against the requested date (SAP proof of delivery). Answer sent to the customer.'
FROM ncr_finding f WHERE i.sys_id = f.sys_id AND f.finding = 'on time per SAP';

.mode box
SELECT finding, count(*) AS incidents, round(sum(penalty_eur)) AS penalty_eur, list(DISTINCT carrier_name) AS carriers
FROM ncr_finding GROUP BY ALL ORDER BY incidents DESC;
