"""Check the packaged compiler against the selected native CPython SDK."""

import argparse
from pathlib import Path
import subprocess
import sys
import sysconfig


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("--free-threaded", action="store_true")
    parser.add_argument("--publication", action="store_true")
    parser.add_argument("--list-lifetime", action="store_true")
    parser.add_argument("--record-construction", action="store_true")
    args = parser.parse_args()
    is_free_threaded = bool(sysconfig.get_config_var("Py_GIL_DISABLED"))
    expected_version = (3, 15) if args.free_threaded else (3, 12)
    if sys.version_info[:2] != expected_version or is_free_threaded != args.free_threaded:
        raise SystemExit(f"Unexpected interpreter and ABI: {sys.version}")
    if is_free_threaded and sys._is_gil_enabled():
        raise SystemExit("The free-threaded interpreter started with its GIL enabled")

    sdk = args.sdk.resolve(strict=True)
    include = Path(sysconfig.get_path("include")).resolve(strict=True)
    if not (include / "Python.h").is_file():
        raise SystemExit(f"Missing Python SDK headers in {include}")
    fixture = Path(__file__).with_name("cpython-sdk-probe.cpp")
    if sys.platform == "win32":
        compiler = sdk / "bin/clang.exe"
        native_options = ["--driver-mode=g++", "--target=x86_64-pc-windows-msvc", "-nostdinc++",
                          "-isystem", str(sdk / "include/c++/v1")]
        if is_free_threaded:
            native_options.append("-DPy_GIL_DISABLED=1")
    else:
        compiler = sdk / "bin/clang++"
        native_options = ["-stdlib=libc++"]
    subprocess.run([compiler, "--version"], check=True)
    flags = [compiler, *native_options, "-isystem", include, "-std=c++20", "-fsafe-cxx",
             "-fsafe-c-bounds=proven", "-Werror", "-fsyntax-only"]
    limited = "-DPy_TARGET_ABI3T=0x030F0000" if is_free_threaded else "-DPy_LIMITED_API=0x030C0000"
    cases = (
        (None, None),
        ("TEST_WRONG_CODEC", "an unproven CPython call or slot adapter"),
        ("TEST_WRONG_LENGTH", "an unproven CPython call or slot adapter"),
        ("TEST_ESCAPE", "SCX0215"),
    )
    matrix = [(fixture, cases)]
    if args.publication:
        rejected = "an unproven CPython call or slot adapter"
        matrix.append((fixture.with_name("cpython-publication-probe.cpp"), (
            (None, None),
            ("TEST_FILENAME_INSTEAD", rejected),
            ("TEST_SHIFTED_ALIAS", rejected),
            ("TEST_WRONG_UTF8_MODE", rejected),
        )))
    if args.list_lifetime:
        rejected = "an unproven CPython call or slot adapter"
        matrix.append((fixture.with_name("cpython-list-lifetime-probe.cpp"), (
            (None, None),
            ("TEST_UNFILLED_LIST", rejected),
            ("TEST_UNCHECKED_CALLBACK", rejected),
            ("TEST_BORROWED_CLAIM", "construction of a CPython reference owner without a proven input claim"),
        )))
    if args.record_construction:
        matrix.append((fixture.with_name("native-allocation-owner-probe.cpp"), (
            (None, None),
            *((f"CASE={case}", "SCX0048") for case in range(1, 7)),
        )))
        matrix.append((fixture.with_name("allocated-record-reference.cpp"), ((None, None),)))
        for suffix, diagnostic in (
            ("no-attachment", "an unproven CPython call or slot adapter"),
            ("wrong-slot", "an unproven CPython call or slot adapter"),
            ("wrong-item-count", "an unproven CPython call or slot adapter"),
            ("indirect-claim", "without a proven input claim"),
        ):
            matrix.append((
                fixture.with_name(f"allocated-record-reference-{suffix}.cpp"),
                ((None, diagnostic),),
            ))
    for source, probes in matrix:
        for mode, defines in (("full", []), ("limited", [limited])):
            for define, diagnostic in probes:
                command = [*flags, *defines, source]
                if define:
                    command.append(f"-D{define}")
                result = subprocess.run(command, capture_output=True, text=True, timeout=90)
                output = result.stdout + result.stderr
                if diagnostic:
                    passed = result.returncode == 1 and diagnostic in output
                else:
                    passed = result.returncode == 0
                case = f"{source.stem} {mode} {define or 'positive'}"
                if not passed:
                    raise SystemExit(f"{case}: exit {result.returncode}\n{output}")
                print(f"{case} PASS")


if __name__ == "__main__":
    main()
