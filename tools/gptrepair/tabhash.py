#!/usr/bin/env python3
# tabhash.py IMG - sha256 of the gpt areas (mbr+primary, backup) for boot checks
import hashlib, os, sys
p = sys.argv[1]
n = os.path.getsize(p)
with open(p, 'rb') as f:
    h = hashlib.sha256()
    h.update(f.read(34 * 512))
    f.seek(n - 33 * 512)
    h.update(f.read(33 * 512))
print(h.hexdigest())
