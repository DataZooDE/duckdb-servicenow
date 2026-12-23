"""Print how many compilations to run at once: one per 3 GB of memory that is free now, at most 8 and ninja's own default
(cores + 2). Free, not installed: other programs share the machine."""

import os


def free_gb() -> float:
    try:
        with open("/proc/meminfo") as f:
            return next(int(line.split()[1]) for line in f if line.startswith("MemAvailable")) / 2**20
    except (OSError, StopIteration):
        return 6


print(max(1, min(int(free_gb() / 3), (os.cpu_count() or 1) + 2, 8)))
