-- 03_seed.sql: the service desk's side. Forty customer complaints about deliveries of the last twelve weeks,
-- as the service desk records them from e-mails: what the customer says, not what SAP knows. They are built from
-- real SAP deliveries so that the matching in 04 has something to find. Every incident carries the tag.

.mode trash
SELECT CASE WHEN count(*) > 0
            THEN error('incidents tagged ' || getvariable('tag') || ' exist already: run cleanup first') END
FROM sn.incident WHERE correlation_id = getvariable('tag');

-- candidates: road deliveries of contract customers, proof of delivery in the last twelve weeks
CREATE OR REPLACE TEMP TABLE candidate AS
SELECT f.*, cu.city, o.customer_po, hash(f.delivery || 'ncr') AS draw
FROM delivery_fact f
JOIN sap_customer cu USING (customer)
JOIN sap_order o USING (sales_order)
WHERE f.tier IS NOT NULL AND f.route IN ('DE0001', 'EU0002', 'EU0003')
  AND f.pod > (SELECT today - 84 FROM anchor);

-- what the customers write about (kind) and how many of each; each delivery at most once
CREATE OR REPLACE TEMP TABLE complaint AS
(SELECT 'late' AS kind, * FROM candidate WHERE carrier_late AND customer_late AND NOT dispatched_late ORDER BY draw LIMIT 22)
UNION ALL
(SELECT 'late', * FROM candidate WHERE dispatched_late AND customer_late AND NOT carrier_late ORDER BY draw LIMIT 6);
INSERT INTO complaint SELECT 'late_po', * FROM candidate
WHERE customer_late AND delivery NOT IN (SELECT delivery FROM complaint) ORDER BY draw DESC LIMIT 4;
INSERT INTO complaint SELECT 'late_claimed', * FROM candidate
WHERE NOT customer_late AND delivery NOT IN (SELECT delivery FROM complaint) ORDER BY draw LIMIT 3;
INSERT INTO complaint SELECT 'damage', * FROM candidate
WHERE NOT customer_late AND delivery NOT IN (SELECT delivery FROM complaint) ORDER BY draw DESC LIMIT 4;
INSERT INTO complaint SELECT 'no_reference', * FROM candidate
WHERE customer_late AND delivery NOT IN (SELECT delivery FROM complaint) ORDER BY draw LIMIT 1;

INSERT INTO snw.incident (short_description, description, category, contact_type, urgency, impact, correlation_id)
SELECT CASE kind
         WHEN 'late' THEN 'Late delivery ' || delivery || ' - ' || customer_name
         WHEN 'late_po' THEN 'Order ' || customer_po || ' arrived late - ' || customer_name
         WHEN 'late_claimed' THEN 'Late delivery ' || delivery || ' - ' || customer_name
         WHEN 'damage' THEN 'Damaged goods in delivery ' || delivery || ' - ' || customer_name
         ELSE 'Pumps arrived late - ' || customer_name END,
       CASE kind
         WHEN 'late' THEN customer_name || ' (' || city || ') writes that delivery ' || delivery || ' arrived on '
              || strftime(pod, '%d.%m.%Y') || '. They had asked for ' || strftime(requested, '%d.%m.%Y')
              || ' and ask whether the contract penalty applies.'
         WHEN 'late_po' THEN customer_name || ' (' || city || ') writes that the pumps of their purchase order '
              || customer_po || ' arrived ' || days_late || ' days late. No delivery number given.'
         WHEN 'late_claimed' THEN customer_name || ' (' || city || ') writes that delivery ' || delivery
              || ' arrived late: they had expected it on ' || strftime(pod - 3, '%d.%m.%Y') || '.'
         WHEN 'damage' THEN customer_name || ' (' || city || ') reports two damaged pallets in delivery '
              || delivery || ' (received ' || strftime(pod, '%d.%m.%Y') || '); photos are attached to the e-mail.'
         ELSE customer_name || ' (' || city || ') calls: the last pumps came late again. They gave no order or delivery number.' END,
       {'value': 'inquiry'},
       {'value': CASE WHEN kind = 'no_reference' THEN 'phone' ELSE 'email' END},
       {'value': CASE tier WHEN 'PLAT' THEN '1' WHEN 'GOLD' THEN '2' ELSE '3' END},
       {'value': '3'},
       getvariable('tag')
FROM complaint
ORDER BY pod, delivery;

.mode box
SELECT count(*) AS incidents, list(DISTINCT status) AS status, count(*) FILTER (verification = 'matched') AS verified
FROM servicenow_last_commit();
