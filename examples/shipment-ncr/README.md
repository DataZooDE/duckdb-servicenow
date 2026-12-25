# Shipment non-conformity: from the complaint in ServiceNow to the carrier decision

Customers complain about late and damaged deliveries. The service desk records each complaint as an incident in
ServiceNow; the facts about it (when it was asked for, when it left, which carrier, what the contract says) are in
SAP. This example joins the two in one DuckDB session, checks every complaint against SAP, finds the carrier that
costs money, forecasts the next quarter, optimizes two decisions, and hands the proposal back to ServiceNow as a
problem to sign off. Nothing is written to SAP.

```
ServiceNow incidents ──► 04 match against SAP ──► work notes, false alarms resolved
         ▲                        │
         │                 05 carriers by EUR at risk
         │                 06 forecast (volume) and late rates
         │                 07 optimize: flows for the quarter, the free truck this week
         └──────────────── 08 problem per proposed change, incidents as evidence
SAP: OData (deliveries, sales orders) + RFC (shipments, freight, routes, contracts) ──► 01, 02
```

| Step | What it does | Reads | Writes |
|---|---|---|---|
| `01_sap.sql` | copies what is needed from SAP into `ncr.duckdb` | SAP OData + RFC | local |
| `02_facts.sql` | one row per delivery: late for the customer, late by the carrier, dispatched late, contract penalty | local | local |
| `03_seed.sql` | 40 customer complaints as incidents, built from real deliveries (the service desk's side) | local | ServiceNow |
| `04_match.sql` | reads the complaints back, finds the delivery, writes SAP's evidence as a work note, resolves what SAP disproves | ServiceNow | ServiceNow |
| `05_inform.sql` | carriers ranked by the penalties they caused against the freight they were paid | local | — |
| `06_forecast.sql` | deliveries per route for the next 13 weeks (anofox_forecast), each carrier's late share | local | — |
| `07_optimize.sql` | knapsacks (anofox_optimize): which customer flows move next quarter; who gets this week's free truck, four ways | local | — |
| `08_problem.sql` | one problem per proposed change with its numbers; the complaints that prove it point to it | local | ServiceNow |
| `verify.sql` | reads back what the example left on the instance | ServiceNow | — |
| `cleanup.sql` | deletes the example's incidents and problems (by `correlation_id`), nothing else | — | ServiceNow |

## What you need

- DuckDB 2.0 and the extensions `servicenow`, `erpl_odata`, `anofox_forecast`, `anofox_optimize` (community) and `erpl`
  (RFC, from `https://get.erpl.io`, needs the SAP NW RFC SDK and `-unsigned`):

  ```sql
  INSTALL servicenow FROM community; INSTALL erpl_odata FROM community;
  INSTALL anofox_forecast FROM community; INSTALL anofox_optimize FROM community;
  INSTALL erpl FROM 'https://get.erpl.io';
  ```
- An SAP system with the [erpl-sap-demo](https://github.com/DataZooDE/erpl-sap-demo) company at size M (a pump maker
  with four hauliers; generated data, no real company): its OData mirrors `ZAPI_OUTBOUND_DELIVERY_SRV` and
  `ZAPI_SALES_ORDER_SRV` and the tables `ZFFD_*`. On a real S/4HANA system the same queries read
  `API_OUTBOUND_DELIVERY_SRV` and `API_SALES_ORDER_SRV`, and VTTK, VTTP, VFKP, TVRO and your own contract table over RFC.
- A ServiceNow instance and a user who may create incidents and problems.

## Run it

Credentials come from the environment only (`run.sh` lists every variable):

```bash
export SAP_PASSWORD=...  SERVICENOW_URL=https://<instance>.service-now.com  SERVICENOW_USER=...  SERVICENOW_PASSWORD=...
export NWRFC_LIB=/path/to/nwrfcsdk/linux/lib
examples/shipment-ncr/run.sh            # all steps and verify; about 4 minutes, 3 of them for the SAP copy
examples/shipment-ncr/run.sh 05 06 07   # single steps; they share ncr.duckdb
examples/shipment-ncr/run.sh cleanup    # remove the incidents and problems again
```

In this repository, `scripts/with_pdi_env.sh examples/shipment-ncr/run.sh` takes the instance from `.env`.
Every record the example writes carries `correlation_id = 'duckdb-sn-test:shipment-ncr'` (`NCR_TAG`); 03 and 08 stop if
records with it exist already.

## The run, step by step

The output below is from a run on 18 December 2026 against the demo's size-M data (anchor 7 December 2026) and a
ServiceNow developer instance.

### 01, 02: SAP

The documents come over OData, as an S/4HANA system serves them; shipments, freight cost items, routes and the
customers' contracts (a customer extension, `ZFFD_SLA`) have no OData API and come over RFC.

```
deliveries 18494 · delivery items 55811 · order items 62020 · shipments 2024 · freight items 1739 · contracts 82
```

Not every late delivery is the carrier's fault. Of 16,474 delivered, 8,996 arrived after the date the customer asked
for; the carrier lost time on 4,623, the plant (goods issue too late) on 6,227. The contract penalties add up to
EUR 1.11 million over two years. In the last twelve weeks the carrier Łyczek was late on 38 % of its EU0002 loads.

### 03, 04: the complaints, checked against SAP

The 40 complaints mention a delivery number, a purchase order number or nothing. `04_match.sql` reads them back,
finds the delivery (a purchase order leads to its last delivery) and writes what SAP shows:

```
late: carrier                 23 incidents   EUR 1,725 penalties   Röhricht, Łyczek
late: dispatched late          9             EUR 2,875             Hendriks, Łyczek, Röhricht
damage claim against carrier   4                                   Łyczek, Röhricht
on time per SAP                3   → resolved, with the reason
no reference                   1   → note: ask the customer for a number
```

A work note as the service desk sees it:

```
SAP check (on time per SAP)
Delivery 0080115010, order 0000113287, customer 0000020074 (GOLD)
Requested 25.09.2026, goods issue 24.09.2026, proof of delivery 25.09.2026
Route DE0001 (1 days transit), carrier Röhricht Spedition GmbH, shipment 0000101519
```

The work notes and the resolution go out as one `UPDATE … FROM` each; the extension sends one request per incident and
reads every change back (`servicenow_last_commit()`).

### 05: which carrier costs what (last twelve weeks, road routes)

```
carrier       deliveries  late share  freight EUR  penalties caused EUR  per EUR freight  confirmed late  damage
Łyczek               740       0.378       97,626                13,073            0.134              16       1
Röhricht           1,146       0.060      130,160                 3,610            0.028               7       3
Kašpar                78       0.0          7,150                     —                —               0       0
Hendriks             130       0.0         11,084                     —                —               0       0
```

"Penalties caused" counts only deliveries the carrier alone made late (dispatched on time).

### 06: forecast

Deliveries per route and week, AutoETS, checked on the 13 weeks before the cut (WAPE, lower is better):

```
route   WAPE AutoETS  WAPE mean of last 13 weeks   next 13 weeks
DE0001         0.086                       0.104           1,114
EU0002         0.093                       0.111             947
EU0003         0.171                       0.186             265
```

The carriers' late shares are counted, not forecast: a carrier is on time for weeks, then a third of a week's loads are
late, and a model on weekly shares settles on the last weeks' level (Röhricht: 0.0 against 0.046 counted). The share of
the last 26 weeks, one late and one on-time delivery added, the newest four weeks left out (their late loads are
still on the road):

```
Łyczek 0.407 (1,196 of 2,940) · Röhricht 0.046 · Kašpar 0.005 · Hendriks 0.004
```

The data holds a natural experiment: thirteen weeks before the cut, route DE0001 changed its carrier from Łyczek to
Röhricht. Its late share fell from 0.311 to 0.069; the routes that kept theirs went from 0.304 to 0.273.

### 07: two decisions

**Next quarter.** Łyczek carries 49 customer flows (customer × route), 63.8 deliveries a week. The reliable carriers
have 57.5 deliveries a week to spare (their 90th-percentile week, minus the load they carry). Which flows move? A
knapsack: value = penalties and freight saved over 13 weeks, weight = deliveries per week.

```
flows moved 18 · 22.8 deliveries per week · EUR 24,710 saved in the quarter
EU0002 → Kašpar   9 flows   21.2 per week   EUR 21,402
EU0003 → Kašpar   9 flows    1.7 per week   EUR  3,308
```

Only 18 flows are worth moving: for customers without a contract penalty, the switch costs freight and saves nothing.

**This week.** The plan starts next week. This week one Kašpar truck has 12 t free, and 103 open deliveries
(47.8 t) of Łyczek's flows wait. Who rides on it depends on what the planner wants (Simon's four strategies):

```
strategy    deliveries  customers   EUR goods value  EUR penalties avoided  platinum/gold
penalties           53          9           134,859                  5,204             48
loyalty             60         15           135,657                  4,891             54
profit              33         18           183,542                  1,421             10
equal fill          14         14           134,085                    448              6
```

### 08: the proposal in ServiceNow

```
PRB0040003  Route EU0002: move 9 customer flows from Łyczek Transport Sp. z o.o. to Kašpar Logistika s.r.o.   16 incidents as evidence
PRB0040004  Route EU0003: move 9 customer flows from Łyczek Transport Sp. z o.o. to Kašpar Logistika s.r.o.    1 incident
```

The problem's description carries the late shares, the expected saving, the flows, the evidence and, for the largest
proposal, this week's four truck options. The evidence incidents go to In Progress with a work note naming their
problem; `first_reported_by_task` points to the most expensive one.

## The dashboard

`dashboard/carrier-decision.sql` shows the run to the planner who signs the problems off, built with
[anofox-visualization](https://github.com/DataZooDE/anofox-visualization) in the ERPL design system
(`dashboard/erpl-theme.json`, inline in the script). Six tabs, one question each:

| Tab | What it answers |
|---|---|
| Decision | the case in five numbers, the loop from ServiceNow to ServiceNow, the penalty per freight euro, the saving per proposal |
| Complaints | what SAP found for each complaint; a click on a finding lists its incidents |
| Carriers | Łyczek's late share over two years, DE0001 before and after its carrier change, what each carrier costs |
| Forecast | volume per route with the AutoETS forecast and its interval (route buttons), the forecast's error, the planning late shares |
| Next quarter | the knapsack's proposal: capacity per carrier before and after, which flows pay for the move, the 18 flows |
| This week's truck | the four strategies as buttons; who rides on the free truck and what each strategy avoids |

Step `09` writes its data, eleven small Parquet files in `dashboard/data` (committed, so the dashboard builds without SAP
or ServiceNow). It reads nothing else. Check it, or publish it as a static site that runs entirely in the browser
(DuckDB-Wasm; filters, tabs and clicks work without a server):

```sh
cd examples/shipment-ncr/dashboard
dashboard --check carrier-decision.sql --data data --strict
dashboard --site . site --data data          # serve site/ from any web server, e.g. python3 -m http.server -d site
```

`dashboard` is the anofox-visualization CLI; `--site` takes the web app from the release asset next to the binary, or
`--app <anofox-visualization>/web` from a checkout.

[flAPI](https://github.com/DataZooDE/flapi/blob/main/docs/guides/mcp-apps.md) can serve the same dashboard inside Claude
or ChatGPT, with the first anofox-visualization release that supports it
([#1580](https://github.com/DataZooDE/anofox-visualization/issues/1580)). flAPI doesn't set `anofox_data`, the folder
`--data` names, but the static site needs it. So give flAPI a copy that names the folder itself, and start flAPI in
`examples/shipment-ncr/dashboard`:

```sh
mkdir -p dashboards
sed "s#getvariable('anofox_data') || '/#'data/#" carrier-decision.sql > dashboards/carrier-decision.sql
```

## Notes

- **Linking incidents to the problem.** The usual field, `incident.problem_id`, is not readable for the integration user
  on the developer instance this ran on, so the example links through work notes and `first_reported_by_task`. Where
  the user may write it, set `problem_id = {'value': pn.sys_id}` in the last `UPDATE` of `08_problem.sql`.
- **`$select` on every OData read.** It sends only the fields used. It also keeps `odata_read` from reading
  `CreationTime`, an `Edm.Time` that erpl_odata up to v2026.11.25 reads as NULL with a warning
  ([erpl-odata#287](https://github.com/DataZooDE/erpl-odata/issues/287), fixed by #288).
- **Each step is its own DuckDB process** (`run.sh`), so state that later steps need is kept in tables
  (`planner_input`, `anchor`, `cut`), not in variables. The anofox table macros take column names as identifiers;
  `00_connect.sql` sets `table_function_identifier_conversion`, which prints a deprecation warning on DuckDB 2.0.
- **Penalties** follow the demo's contract table: per unit and started week beyond the grace days, capped at the
  contract's share of the item value. The pattern probe `customer_penalties` of erpl-sap-demo counts the same way.
