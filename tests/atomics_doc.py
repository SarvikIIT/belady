"""atomics_doc.py: docs/atomics.md must list every atomic operation, with the right line number.

Usage: python3 tests/atomics_doc.py
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).parent.parent

in_code = set()
for path in [*ROOT.glob("src/*"), *ROOT.glob("bench/*.h"), *ROOT.glob("bench/*.cpp"),
             *ROOT.glob("rocksdb/*.h"), *ROOT.glob("rocksdb/*.cpp")]:
    for number, line in enumerate(path.read_text().splitlines(), 1):
        if "memory_order_" in line.split("//")[0]:
            in_code.add(f"{path.name}:{number}")

in_doc = set(re.findall(r"^\| (\w+\.\w+:\d+)", (ROOT / "docs/atomics.md").read_text(), re.M))

if in_code != in_doc:
    sys.exit(f"only in the code: {sorted(in_code - in_doc)}\nonly in the doc: {sorted(in_doc - in_code)}")
print(f"docs/atomics.md lists all {len(in_code)} atomic operations")
