-- 00_connect.sql: read before every step (run.sh). Credentials come from the environment only.
.bail on
.mode trash
LOAD erpl_odata;
LOAD erpl;
LOAD servicenow;
LOAD anofox_forecast;
LOAD anofox_optimize;
-- anofox's table macros take column names as identifiers
SET table_function_identifier_conversion = 'ENABLE_IMPLICIT_STRING';

CREATE OR REPLACE SECRET sap_http (TYPE http_basic, SCOPE getenv('SAP_ODATA_URL'),
    USERNAME getenv('SAP_USER'), PASSWORD getenv('SAP_PASSWORD'));
CREATE OR REPLACE SECRET sap_rfc (TYPE sap_rfc, ASHOST getenv('SAP_ASHOST'), SYSNR getenv('SAP_SYSNR'),
    CLIENT getenv('SAP_CLIENT'), USER getenv('SAP_USER'), PASSWD getenv('SAP_PASSWORD'), LANG 'EN');
CREATE OR REPLACE SECRET sn (TYPE servicenow, INSTANCE getenv('SERVICENOW_URL'),
    USERNAME getenv('SERVICENOW_USER'), PASSWORD getenv('SERVICENOW_PASSWORD'));

-- reading needs nothing more; writing needs an ATTACH that says so
ATTACH '' AS sn (TYPE servicenow, SECRET sn);
ATTACH '' AS snw (TYPE servicenow, SECRET sn, READ_ONLY false);

-- every record the example writes carries this correlation_id; cleanup.sql removes them
SET VARIABLE tag = getenv('NCR_TAG');
.mode box
