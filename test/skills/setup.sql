LOAD servicenow;
CREATE SECRET acme_login (TYPE servicenow, INSTANCE 'https://acme.service-now.com', USERNAME 'svc_duckdb', PASSWORD getenv('SN_PASSWORD'));
ATTACH 'acme.service-now.com' AS sn (TYPE servicenow);
ATTACH 'acme.service-now.com' AS snw (TYPE servicenow, READ_ONLY false);
