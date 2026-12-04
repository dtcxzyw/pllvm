"""Optimization remark command-line options."""

from __future__ import annotations

import argparse


def _append_remark_option(namespace: argparse.Namespace, option: str) -> None:
    options = getattr(namespace, "remark_options", None)
    if options is None:
        options = []
        namespace.remark_options = options
    options.append(option)


class _RemarkValueAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"{option_string}={values}")


class _RemarkGroupAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"-R{values}")


class _RemarkFlagAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, option_string)


class _RemarkFormatAction(argparse.Action):
    def __call__(self, parser, namespace, values, option_string=None):
        _append_remark_option(namespace, f"-fsave-optimization-record={values}")


def _add_remark_options(parser: argparse.ArgumentParser) -> None:
    parser.add_argument(
        "-Rpass",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report transformations performed by matching passes",
    )
    parser.add_argument(
        "-Rpass-missed",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report transformations that were not performed",
    )
    parser.add_argument(
        "-Rpass-analysis",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="report the analysis behind a transformation decision",
    )
    parser.add_argument(
        "-R",
        dest="remark_group",
        action=_RemarkGroupAction,
        metavar="<remark>",
        help="enable the specified remark group",
    )
    parser.add_argument(
        "-fsave-optimization-record",
        action=_RemarkFlagAction,
        nargs=0,
        help="write an optimization record",
    )
    parser.add_argument(
        "-fno-save-optimization-record",
        action=_RemarkFlagAction,
        nargs=0,
        help="disable an optimization record",
    )
    parser.add_argument(
        "-foptimization-record-file",
        action=_RemarkValueAction,
        metavar="<file>",
        help="write the optimization record to a specific file",
    )
    parser.add_argument(
        "-foptimization-record-passes",
        action=_RemarkValueAction,
        metavar="<regex>",
        help="restrict the optimization record to matching passes",
    )
    parser.add_argument(
        "-fdiagnostics-show-hotness",
        action=_RemarkFlagAction,
        nargs=0,
        help="include profile hotness in remarks",
    )
    parser.add_argument(
        "-fno-diagnostics-show-hotness",
        action=_RemarkFlagAction,
        nargs=0,
        help="disable profile hotness in remarks",
    )
    parser.add_argument(
        "--save-optimization-record-format",
        action=_RemarkFormatAction,
        metavar="<format>",
        help=argparse.SUPPRESS,
    )


def _remark_options(args: argparse.Namespace) -> list[str]:
    return list(getattr(args, "remark_options", []) or [])


def _normalize_remark_arguments(argv: list[str]) -> list[str]:
    normalized: list[str] = []
    for index, argument in enumerate(argv):
        if argument == "--":
            normalized.extend(argv[index:])
            break
        if argument.startswith("-fsave-optimization-record="):
            normalized.append(
                "--save-optimization-record-format=" + argument.split("=", 1)[1]
            )
        else:
            normalized.append(argument)
    return normalized
