"""Run a program and verify its exit status (lit helper)."""

import os
import subprocess
import sys


def main() -> int:
    executable = sys.argv[1]
    expected = int(sys.argv[2])
    arguments = sys.argv[3:]
    directory = os.path.dirname(os.path.abspath(executable))
    environment = dict(os.environ)
    for name in ("PATH", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH"):
        value = environment.get(name)
        environment[name] = directory + (os.pathsep + value if value else "")
    result = subprocess.run([executable, *arguments], env=environment)
    return 0 if result.returncode == expected else 1


if __name__ == "__main__":
    raise SystemExit(main())
