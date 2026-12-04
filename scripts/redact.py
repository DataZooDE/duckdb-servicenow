#!/usr/bin/env python3
"""Copy stdin to stdout with the PDI credentials replaced: sqllogictest prints failing SQL after substitution."""
import os
import sys

secrets = [(os.environ.get(f"SERVICENOW_PDI_{k}", ""), f"<{k.lower()}>") for k in ("PASSWORD", "USER", "URL")]
password = secrets[0][0]
if 0 < len(password) < 4 or "\n" in password:
    sys.exit("redact.py: this password is too short or has a line break; it cannot be redacted safely, so nothing is shown")
secrets = [(s, r) for s, r in secrets if len(s) >= 4]
for line in sys.stdin:
    for secret, shown in secrets:
        line = line.replace(secret, shown).replace(secret.replace("'", "''"), shown)
    sys.stdout.write(line)
    sys.stdout.flush()
