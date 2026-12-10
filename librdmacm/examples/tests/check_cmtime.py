#!/usr/bin/env python3
"""Build and run hardware-free checks against the actual benchmark sources."""
import argparse
from pathlib import Path
import subprocess
import resource


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build", required=True, type=Path, help="rdma-core CMake build directory")
    args = parser.parse_args()
    build = args.build.resolve()
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    source = Path(__file__).resolve().parent
    root = source.parents[2]
    out = build / "methodology-check"
    out.mkdir(exist_ok=True)
    common = ["gcc", "-std=gnu11", "-Wall", "-Wextra", "-Werror",
              "-Wno-sign-compare", "-Wno-unused-parameter",  # existing upstream source warnings
              "-ffunction-sections", "-fdata-sections", "-I", str(build / "include"),
              "-I", str(root), "-Wl,--gc-sections", "-L", str(build / "lib"),
              f"-Wl,-rpath,{build / 'lib'}"]
    for name in ("cmtime_trace_test", "cmtime_tcp_segment_test"):
        subprocess.run([*common, str(source / (name + ".c")), "-lrdmacm", "-libverbs",
                        "-lpthread", "-o", str(out / name)], check=True)
    checked = 0
    def run(name, arguments, label):
        nonlocal checked
        with (out / (label + "-client.log")).open("w") as stdout:
            result = subprocess.run([str(out / name), *map(str, arguments)], stdout=stdout,
                                    stderr=subprocess.PIPE, timeout=15)
            assert result.returncode == 0, (label, result.returncode, result.stderr.decode())
        checked += 1
    for role in (0, 1):
        run("cmtime_trace_test", [role], f"cm-role-{role}")
    for layout in (0, 1):
        for count in (0, 1, 2, 130):
            for size in (0, 4096):
                label = f"tcp-{layout}-{count}-{size}"
                run("cmtime_tcp_segment_test", [count, size, "ok", out / (label + "-server.log"), layout], label)
        for scenario in ("register-failure", "size-mismatch", "legacy-mismatch", "layout-mismatch"):
            label = f"tcp-{layout}-{scenario}"
            run("cmtime_tcp_segment_test", [4, 4096, scenario, out / (label + "-server.log"), layout], label)
    for extra in (["--seg-pre-qp"], ["--segment-bytes", "4294967295", "-c", "2"]):
        result = subprocess.run([str(build / "bin/cmtime_tcp"), "-d", "mock", *extra],
                                stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=5)
        assert result.returncode != 0
        assert b"Usage:" in result.stderr
        checked += 1
    print(f"{checked} hardware-free CM/TCP checks passed; logs: {out}")


if __name__ == "__main__":
    main()
