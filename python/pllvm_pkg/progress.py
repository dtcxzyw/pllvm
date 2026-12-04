"""Build progress reporting for the package tool."""

from __future__ import annotations

import sys
import threading
from typing import TextIO


class BuildTask:
    """One unit of reported build work."""

    def __init__(self, progress: BuildProgress, label: str) -> None:
        self.progress = progress
        self.label = label
        self.finished = False

    def start(self) -> None:
        self.progress.start(self.label)

    def finish(self, status: str) -> None:
        if self.finished:
            return
        self.finished = True
        self.progress.finish(self.label, status)


class BuildProgress:
    """Reports target completion on a TTY or one line per target elsewhere."""

    def __init__(self, verbose: bool = False, stream: TextIO | None = None) -> None:
        self.verbose = verbose
        self.stream = stream if stream is not None else sys.stderr
        self.tty = self.stream.isatty()
        self._lock = threading.Lock()
        self._total = 0
        self._done = 0
        self._active = 0
        self._width = 0

    def add(self, label: str) -> BuildTask:
        with self._lock:
            self._total += 1
        return BuildTask(self, label)

    def start(self, label: str) -> None:
        with self._lock:
            self._active += 1
            self._render(f"[{self._done}/{self._total}] building {label}")

    def finish(self, label: str, status: str) -> None:
        with self._lock:
            self._active = max(0, self._active - 1)
            self._done += 1
            if self._done > self._total:
                self._total = self._done
            line = f"[{self._done}/{self._total}] {status} {label}"
            if self.verbose:
                return
            if not self.tty:
                print(line, file=self.stream, flush=True)
                return
            self._render(line)
            if self._active == 0:
                self.stream.write("\n")
                self.stream.flush()
                self._width = 0

    def clear(self) -> None:
        """Clear the transient line before subprocess output."""
        if self.verbose or not self.tty:
            return
        with self._lock:
            if self._width:
                self.stream.write("\r" + " " * self._width + "\r")
                self.stream.flush()
                self._width = 0

    def _render(self, line: str) -> None:
        if self.verbose or not self.tty:
            return
        width = max(len(line), self._width)
        self.stream.write("\r" + line.ljust(width))
        self.stream.flush()
        self._width = len(line)
