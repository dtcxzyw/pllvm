"""Verify that files exist (lit helper)."""

import os
import sys


def main() -> int:
    return 0 if all(os.path.isfile(path) for path in sys.argv[1:]) else 1


if __name__ == "__main__":
    raise SystemExit(main())
