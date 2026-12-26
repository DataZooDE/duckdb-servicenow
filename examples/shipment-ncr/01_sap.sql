-- 01_sap.sql: copy what the example needs from SAP into the local file ncr.duckdb.
-- The documents come over OData, as an S/4HANA system serves them (API_OUTBOUND_DELIVERY_SRV,
-- API_SALES_ORDER_SRV). Shipments, freight costs, routes and the customer contracts have no OData API
-- in this system (the contracts are a customer extension, ZFFD_SLA): they come over RFC.

SET VARIABLE odata = getenv('SAP_ODATA_URL');
SET VARIABLE client = '?sap-client=' || getenv('SAP_CLIENT');

-- OData: outbound deliveries (header and items), sales orders (header, items, schedule line 1)
CREATE OR REPLACE TABLE sap_delivery AS
SELECT DeliveryDocument AS delivery, ShipToParty AS customer, ActualDeliveryRoute AS route,
       ActualGoodsMovementDate::DATE AS goods_issue, ProofOfDeliveryDate::DATE AS pod,
       HeaderGrossWeight AS weight_kg
FROM odata_read(getvariable('odata') || '/ZAPI_OUTBOUND_DELIVERY_SRV/A_OutbDeliveryHeader' || getvariable('client')
    || '&$select=DeliveryDocument,ShipToParty,ActualDeliveryRoute,ActualGoodsMovementDate,ProofOfDeliveryDate,HeaderGrossWeight');

CREATE OR REPLACE TABLE sap_delivery_item AS
SELECT DeliveryDocument AS delivery, DeliveryDocumentItem AS item, ReferenceSDDocument AS sales_order,
       ReferenceSDDocumentItem AS order_item, Material AS material, ActualDeliveryQuantity AS qty
FROM odata_read(getvariable('odata') || '/ZAPI_OUTBOUND_DELIVERY_SRV/A_OutbDeliveryItem' || getvariable('client')
    || '&$select=DeliveryDocument,DeliveryDocumentItem,ReferenceSDDocument,ReferenceSDDocumentItem,Material,ActualDeliveryQuantity');

CREATE OR REPLACE TABLE sap_order AS
SELECT SalesOrder AS sales_order, SoldToParty AS customer, PurchaseOrderByCustomer AS customer_po
FROM odata_read(getvariable('odata') || '/ZAPI_SALES_ORDER_SRV/A_SalesOrder' || getvariable('client')
    || '&$select=SalesOrder,SoldToParty,PurchaseOrderByCustomer');

CREATE OR REPLACE TABLE sap_order_item AS
SELECT i.SalesOrder AS sales_order, i.SalesOrderItem AS order_item, i.RequestedQuantity AS ordered_qty,
       i.NetAmount AS net_value, s.RequestedDeliveryDate::DATE AS requested
FROM odata_read(getvariable('odata') || '/ZAPI_SALES_ORDER_SRV/A_SalesOrderItem' || getvariable('client')
    || '&$select=SalesOrder,SalesOrderItem,RequestedQuantity,NetAmount') i
JOIN odata_read(getvariable('odata') || '/ZAPI_SALES_ORDER_SRV/A_SalesOrderScheduleLine' || getvariable('client')
    || '&$select=SalesOrder,SalesOrderItem,ScheduleLine,RequestedDeliveryDate') s
  ON s.SalesOrder = i.SalesOrder AND s.SalesOrderItem = i.SalesOrderItem AND s.ScheduleLine = '1';

-- RFC: shipments with their carrier, freight cost items, routes, carriers, customers, contracts
CREATE OR REPLACE TABLE sap_shipment AS
SELECT p.VBELN AS delivery, k.TKNUM AS shipment, k.TDLNR AS carrier
FROM sap_read_table('ZFFD_VTTP') p JOIN sap_read_table('ZFFD_VTTK') k ON k.TKNUM = p.TKNUM;

CREATE OR REPLACE TABLE sap_freight AS
SELECT TDLNR AS carrier, ROUTE AS route, REBEL AS shipment, NETWR AS freight_eur
FROM sap_read_table('ZFFD_VFKP') WHERE FKPTY = 'Z001';

CREATE OR REPLACE TABLE sap_route AS
SELECT ROUTE AS route, BEZEI AS route_name, TRAZT::INTEGER AS transit_days, DISTZ AS km
FROM sap_read_table('ZFFD_TVRO');

CREATE OR REPLACE TABLE sap_carrier AS
SELECT LIFNR AS carrier, NAME1 AS carrier_name, LAND1 AS country
FROM sap_read_table('ZFFD_LFA1') WHERE LIFNR IN (SELECT DISTINCT carrier FROM sap_shipment);

CREATE OR REPLACE TABLE sap_customer AS
SELECT KUNNR AS customer, NAME1 AS customer_name, ORT01 AS city, LAND1 AS country
FROM sap_read_table('ZFFD_KNA1');

CREATE OR REPLACE TABLE sap_contract AS
SELECT KUNNR AS customer, TIER AS tier, GRACE_DAYS AS grace_days, PENALTY_PER_WEEK AS penalty_per_week,
       PENALTY_CAP_PCT AS penalty_cap_pct, VALID_FROM AS valid_from, VALID_TO AS valid_to, CONTRACT AS contract
FROM sap_read_table('ZFFD_SLA');

SELECT 'deliveries' AS what, count(*) AS n FROM sap_delivery UNION ALL
SELECT 'delivery items', count(*) FROM sap_delivery_item UNION ALL
SELECT 'order items', count(*) FROM sap_order_item UNION ALL
SELECT 'shipments', count(DISTINCT shipment) FROM sap_shipment UNION ALL
SELECT 'freight items', count(*) FROM sap_freight UNION ALL
SELECT 'contracts', count(*) FROM sap_contract;
