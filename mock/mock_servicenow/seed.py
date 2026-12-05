"""Deterministic demo data: users, groups, CIs and a task hierarchy."""

from __future__ import annotations

import datetime as dt
import random

FIRST = ["Anna", "Ben", "Clara", "David", "Eva", "Felix", "Greta", "Hans", "Ida", "Jonas",
         "Katrin", "Lukas", "Mia", "Nils", "Olga", "Paul", "Rita", "Stefan", "Tina", "Uwe"]
LAST = ["Schmidt", "Müller", "Weber", "Wagner", "Becker", "Hoffmann", "Schulz", "Koch", "Richter", "Klein"]
GROUPS = ["Service Desk", "Network", "Database", "Plant Maintenance", "Procurement"]
INCIDENT_TEXT = ["Email not syncing", "VPN drops every hour", "Printer offline in hall 3",
                 "SAP GUI login fails", "Laptop overheating", "Conveyor PLC alarm",
                 "Database backup failed", "Password reset", "Network switch down", "Disk full on server"]

PRIORITY_MATRIX = {(1, 1): 1, (1, 2): 2, (2, 1): 2, (1, 3): 3, (2, 2): 3, (3, 1): 3,
                   (2, 3): 4, (3, 2): 4, (3, 3): 5}

BASE = dt.datetime(2026, 1, 1, 8, 0, 0)


def _hex(rng: random.Random) -> str:
    return "%032x" % rng.getrandbits(128)


def load(store) -> None:
    rng = random.Random(42)

    users = []
    for i in range(20):
        name = f"{FIRST[i]} {LAST[i % len(LAST)]}"
        uid = store.insert("sys_user", {
            "sys_id": _hex(rng), "name": name,
            "user_name": f"{FIRST[i].lower()}.{LAST[i % len(LAST)].lower()}",
            "email": f"{FIRST[i].lower()}@example.com", "active": i != 19,
            "department": rng.choice(["IT", "Production", "Finance", "Purchasing"]),
            "sys_created_on": BASE - dt.timedelta(days=400 - i),
        }, user="system")
        users.append(uid)

    groups = [store.insert("sys_user_group", {
        "sys_id": _hex(rng), "name": g, "description": f"{g} team",
        "manager": users[i], "active": True,
    }, user="system") for i, g in enumerate(GROUPS)]

    cis = []
    for i in range(30):
        cls = ["cmdb_ci", "cmdb_ci_computer", "cmdb_ci_server"][i % 3]
        values = {
            "sys_id": _hex(rng), "name": f"{cls.split('_')[-1].upper()}-{i:03d}",
            "serial_number": f"SN{rng.randrange(10**8):08d}", "asset_tag": f"P{1000 + i}",
            "install_status": rng.choice([1, 1, 1, 6, 7]), "cost_center": f"CC{rng.randrange(10, 20)}",
            "u_sap_asset": f"{10000000 + i}",
        }
        if cls != "cmdb_ci":
            values |= {"ram": rng.choice([8192, 16384, 32768]), "os": rng.choice(["Windows 11", "Linux"])}
        if cls == "cmdb_ci_server":
            values["classification"] = rng.choice(["Production", "Development"])
        cis.append(store.insert(cls, values, user="system"))

    def task_values(i: int) -> dict:
        impact, urgency = rng.randint(1, 3), rng.randint(1, 3)
        state = rng.choice([1, 2, 2, 3, 6, 7, 7])
        opened = BASE + dt.timedelta(hours=7 * i + rng.randint(0, 6), minutes=rng.randint(0, 59))
        return {
            "sys_id": _hex(rng), "short_description": rng.choice(INCIDENT_TEXT),
            "description": "Seeded record", "state": state, "impact": impact, "urgency": urgency,
            "priority": PRIORITY_MATRIX[(impact, urgency)], "active": state < 6,
            "assignment_group": rng.choice(groups),
            "assigned_to": rng.choice(users) if rng.random() < 0.8 else None,
            "opened_by": rng.choice(users), "cmdb_ci": rng.choice(cis) if rng.random() < 0.7 else None,
            "opened_at": opened, "closed_at": opened + dt.timedelta(days=2) if state == 7 else None,
            "business_duration": rng.randint(0, 5 * 86400) if state >= 6 else None,
            "sys_created_on": opened, "sys_mod_count": rng.randint(0, 5),
        }

    for i in range(60):
        v = task_values(i)
        v |= {"number": f"INC{10001 + i:07d}", "caller_id": rng.choice(users),
              "category": rng.choice(["inquiry", "software", "hardware", "network", "database"]),
              "u_sap_equipment": f"{rng.randrange(10**7):018d}" if rng.random() < 0.3 else None,
              "resolved_at": v["opened_at"] + dt.timedelta(days=1) if v["state"] >= 6 else None}
        v["business_stc"] = v["business_duration"]
        store.insert("incident", v)
    for i in range(10):
        # the first problem was opened by a user who was deleted since: a value without a display
        gone = {"opened_by": "f" * 32} if i == 0 else {}
        store.insert("problem", task_values(i) | gone | {"number": f"PRB{40001 + i:07d}", "known_error": i % 3 == 0})
    for i in range(10):
        v = task_values(i)
        store.insert("change_request", v | {
            "number": f"CHG{30001 + i:07d}", "type": rng.choice(["normal", "standard", "emergency"]),
            "risk": rng.choice([2, 3, 4]), "start_date": v["opened_at"] + dt.timedelta(days=3),
            "end_date": v["opened_at"] + dt.timedelta(days=3, hours=4)})
    for i in range(10):
        store.insert("sc_req_item", task_values(i) | {
            "number": f"RITM{10001 + i:07d}", "quantity": rng.randint(1, 5),
            "price": round(rng.uniform(50, 3000), 2), "u_sap_po": f"45{rng.randrange(10**8):08d}",
            "u_computer": cis[3 * i + 1] if i < 8 else None})
    # every instance has its administrator, last so that the generated records keep their ids
    store.insert("sys_user", {"sys_id": "6816f79cc0a8016401c5a33be04be441", "name": "System Administrator",
                              "user_name": "admin", "email": "admin@example.com", "active": True})
