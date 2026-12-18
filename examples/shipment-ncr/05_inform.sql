-- 05_inform.sql: which carrier costs us what? For the last twelve weeks on the road lanes: freight paid against the
-- contract penalties the carrier alone caused (late with an on-time dispatch), with the confirmed complaints as evidence.

CREATE OR REPLACE TABLE carrier_risk AS
WITH recent AS (
    SELECT * FROM delivery_fact
    WHERE route IN ('DE0001', 'EU0002', 'EU0003') AND pod > (SELECT today - 84 FROM anchor)
), freight AS (
    SELECT carrier, sum(freight_eur) AS freight_eur
    FROM sap_freight WHERE shipment IN (SELECT shipment FROM recent) GROUP BY carrier
), complaints AS (
    SELECT carrier, count(*) FILTER (finding IN ('late: carrier', 'late: carrier and dispatch')) AS confirmed_late,
           count(*) FILTER (finding = 'damage claim against carrier') AS damage_claims,
           list(number ORDER BY number) FILTER (finding LIKE 'late: carrier%' OR finding LIKE 'damage%') AS incidents
    FROM ncr_finding GROUP BY carrier
)
SELECT r.carrier, r.carrier_name, count(*) AS deliveries,
       round(avg(r.carrier_late::INT), 3) AS carrier_late_share,
       round(f.freight_eur) AS freight_eur,
       round(sum(r.penalty_eur) FILTER (r.carrier_late AND NOT r.dispatched_late)) AS penalties_caused_eur,
       round(sum(r.penalty_eur) FILTER (r.carrier_late AND NOT r.dispatched_late) / f.freight_eur, 3) AS penalty_per_freight_eur,
       coalesce(c.confirmed_late, 0) AS confirmed_late, coalesce(c.damage_claims, 0) AS damage_claims, c.incidents
FROM recent r
LEFT JOIN freight f USING (carrier)
LEFT JOIN complaints c USING (carrier)
GROUP BY r.carrier, r.carrier_name, f.freight_eur, c.confirmed_late, c.damage_claims, c.incidents;

.mode box
SELECT carrier_name, deliveries, carrier_late_share, freight_eur, penalties_caused_eur, penalty_per_freight_eur,
       confirmed_late, damage_claims
FROM carrier_risk ORDER BY penalties_caused_eur DESC NULLS LAST;
