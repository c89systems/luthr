"""Require a successful demo run and exactly one checksum/duration record."""

import re
import subprocess
import sys

expected = sys.argv[1]
result = subprocess.run(sys.argv[2:], stdout=subprocess.PIPE)
if result.returncode:
    sys.exit(f"Demo exited with status {result.returncode}, stdout was {result.stdout!r}")
if not re.fullmatch(expected.encode("ascii") + rb"\t[1-9][0-9]*\n", result.stdout):
    sys.exit(f"Expected checksum {expected} and a positive duration, got {result.stdout!r}")
