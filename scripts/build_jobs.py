"""Print how many compilations to run at once: one per 3 GB of memory, at most ninja's own default (cores + 2)."""

import os

memory_gb = os.sysconf("SC_PAGE_SIZE") * os.sysconf("SC_PHYS_PAGES") / 2**30
print(max(1, min(int(memory_gb / 3), (os.cpu_count() or 1) + 2)))
