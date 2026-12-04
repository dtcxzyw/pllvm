from io import StringIO

from pllvm_pkg.progress import BuildProgress


class TtyBuffer(StringIO):
    def isatty(self) -> bool:
        return True


def test_non_tty_reports_one_line_per_target():
    stream = StringIO()
    progress = BuildProgress(stream=stream)
    task = progress.add("app.main")
    task.start()
    task.finish("built")
    assert stream.getvalue().splitlines() == ["[1/1] built app.main"]


def test_verbose_suppresses_progress():
    stream = TtyBuffer()
    progress = BuildProgress(verbose=True, stream=stream)
    task = progress.add("app.main")
    task.start()
    task.finish("built")
    assert stream.getvalue() == ""


def test_tty_uses_a_transient_line():
    stream = TtyBuffer()
    progress = BuildProgress(stream=stream)
    first = progress.add("app.main")
    second = progress.add("app.lib")
    first.start()
    second.start()
    second.finish("built")
    first.finish("built")
    assert "\r" in stream.getvalue()
    assert stream.getvalue().endswith("\n")
    assert "[2/2] built app.main" in stream.getvalue()
