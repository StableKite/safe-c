"""Check the packaged compiler against the selected native CPython SDK."""

import argparse
from pathlib import Path
import subprocess
import sys
import sysconfig


def record_thread_probes(fixture, free_threaded):
    cast = ("SCX0050", "SCX0220")
    weak = "an unproven CPython call or slot adapter"
    attachment = "a CPython synchronization guard lacks a verified synchronous scope"
    weak_cases = (
        (("TEST_WRONG_WEAK_STATUS", weak), ("TEST_WRONG_WEAK_OUTPUT", weak))
        if free_threaded else (("TEST_BORROWED_WEAK_TARGET", weak),)
    )
    return (
        (fixture.with_name("cpython-record-owner-probe.cpp"), (
            (None, None),
            ("TEST_UNMARKED_ADDRESS", cast),
            ("TEST_FOREIGN_ADDRESS", cast),
            ("TEST_SIGNED_ADDRESS", cast),
            ("TEST_EXTRA_ADDRESS_OPERATION", cast),
            ("TEST_REVERSE_ADDRESS", cast),
            ("TEST_MISSING_WEAK_ATTACHMENT", weak),
            ("TEST_FOREIGN_WEAK_RECEIVER", weak),
            *weak_cases,
        )),
        (fixture.with_name("cpython-thread-attach-probe.cpp"), (
            (None, None),
            ("TEST_FOREIGN_ATTACHMENT_TOKEN", attachment),
            ("TEST_MISSING_ENSURE", attachment),
            ("TEST_MISSING_RELEASE", attachment),
            ("TEST_UNCHECKED_ATTACHMENT_CALL", "SCX0215"),
            ("TEST_OPAQUE_ATTACHMENT_CALL", attachment),
            ("TEST_ESCAPED_ATTACHMENT_CALL", "SCX0056"),
        )),
    )


def float_bytearray_probes(fixture):
    return ((fixture.with_name("cpython-float-bytearray-probe.cpp"), (
        (None, None),
        *((f"TEST_BYTEARRAY_{variant}", ("SCX0050", "SCX0126")) for variant in (
            "DETACHED", "UNSCALED_LIMIT", "BAD_GUARD", "FOREIGN_ALLOCATOR",
            "SHIFTED_SOURCE", "WRONG_WIDTH", "WRONG_COUNT",
        )),
    )),)


def matches_result(returncode, output, diagnostic):
    if diagnostic is None:
        return returncode == 0
    required = (diagnostic,) if isinstance(diagnostic, str) else diagnostic
    return returncode == 1 and all(needle in output for needle in required)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sdk", type=Path)
    parser.add_argument("--free-threaded", action="store_true")
    parser.add_argument("--publication", action="store_true")
    parser.add_argument("--list-lifetime", action="store_true")
    parser.add_argument("--record-construction", action="store_true")
    parser.add_argument("--record-thread", action="store_true")
    parser.add_argument("--float-bytearray", action="store_true")
    parser.add_argument("--registered-base-module", action="store_true")
    parser.add_argument("--owned-record-claims", action="store_true")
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
    if args.record_thread:
        matrix.extend(record_thread_probes(fixture, is_free_threaded))
    if args.float_bytearray:
        matrix.extend(float_bytearray_probes(fixture))
    if args.registered_base_module and not is_free_threaded:
        rejected = ("PyModule_GetDef", "SCX0028")
        matrix.append((fixture.with_name("cpython-registered-base-module-probe.cpp"), (
            (None, None),
            ("TEST_BASE_MODULE_NO_ATTACHMENT", rejected),
            ("TEST_BASE_MODULE_UNCHECKED_TYPE", rejected),
            ("TEST_BASE_MODULE_WRONG_DEFINITION", rejected),
        )))
    if args.owned_record_claims:
        matrix.append((fixture.with_name("cpython-owned-record-claims-probe.cpp"), (
            (None, None),
            ("TEST_WEAK_NO_ATTACHMENT", ("new_weak_reference", "SCX0028")),
            ("TEST_WEAK_UNCHECKED_NULL", ("new_weak_reference", "SCX0028")),
            ("TEST_WEAK_WRONG_SOURCE", ("new_weak_reference", "SCX0028")),
            ("TEST_WEAK_WITH_CALLBACK", ("new_weak_reference", "SCX0028")),
            ("TEST_WEAK_BORROWED", ("new_weak_reference", "SCX0028")),
            ("TEST_REPLACE_BORROWED", ("replace_owned_reference", "SCX0028")),
            ("TEST_MONITOR_UNMARKED", ("Reference take", "SCX0168")),
            ("TEST_MONITOR_UNLOCKED", ("Reference take", "SCX0168")),
            ("TEST_MONITOR_BORROWED", ("Reference take", "SCX0168")),
        )))
    for source, probes in matrix:
        for mode, defines in (("full", []), ("limited", [limited])):
            for define, diagnostic in probes:
                command = [*flags, *defines, source]
                if define:
                    command.append(f"-D{define}")
                result = subprocess.run(command, capture_output=True, text=True, timeout=90)
                output = result.stdout + result.stderr
                case = f"{source.stem} {mode} {define or 'positive'}"
                if not matches_result(result.returncode, output, diagnostic):
                    raise SystemExit(f"{case}: exit {result.returncode}\n{output}")
                print(f"{case} PASS")


if __name__ == "__main__":
    main()
