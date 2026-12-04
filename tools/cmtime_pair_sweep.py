#!/usr/bin/env python3
"""Run one cmtime process per side per round and keep the original timing tables."""

import argparse
import os
from pathlib import Path
import shlex
import socket
import subprocess
import sys
import threading
import time


MODES = ("rdma-cm", "rdma-tcp", "urma-ub", "urma-tcp")
JETTY_STAGES = (
    "create_jetty", "import_jetty", "bind_jetty",
    "unbind_jetty", "unimport_jetty", "delete_jetty",
)


def env(name, default=""):
    return os.environ.get(name, str(default))


def number(name, default, minimum, maximum):
    try:
        value = int(env(name, default))
    except ValueError as exc:
        raise ValueError(f"{name} must be an integer") from exc
    if not minimum <= value <= maximum:
        raise ValueError(f"{name} must be in {minimum}..{maximum}")
    return value


def required(name):
    value = env(name)
    if not value:
        raise ValueError(f"set {name}")
    return value


def benchmark_args(mode, server, timeout_ms, verify, segment_bytes):
    repo = Path(__file__).resolve().parent.parent
    mode_args = []
    if mode == "rdma-cm":
        binary = repo / "build/bin/cmtime"
        controller = required("CONTROLLER_ADDR")
        bind_if, bind_addr = env("BIND_IF"), env("BIND_ADDR")
        if bool(bind_if) == bool(bind_addr):
            raise ValueError("set exactly one of BIND_IF and BIND_ADDR")
        binding = ["-B", bind_if] if bind_if else ["-b", bind_addr]
        mode_args = ["-R", "-Q", "-n", "1", "-P", "2", "-C", controller,
                     "-t", str(timeout_ms), *binding]
        if server:
            mode_args.append("-L")
        sync_host = controller
    elif mode == "rdma-tcp":
        binary = repo / "build/bin/cmtime_tcp"
        device = env("DEV", "mlx5_0")
        port = number("IB_PORT", 1, 1, 255)
        mode_args = ["-R", "-d", device, "-i", str(port), "-t", str((timeout_ms + 999) // 1000)]
        if segment_bytes:
            mode_args += ["--segment-bytes", str(segment_bytes)]
        if env("GID_IDX", 3):
            mode_args += ["-g", str(number("GID_IDX", 3, 0, 255))]
        sync_host = "" if server else required("SERVER_ADDR")
        if server:
            mode_args += ["-b", env("BIND_ADDR", "0.0.0.0") or "0.0.0.0"]
    else:
        binary = repo / "build/urma_cmtime"
        port = number("EID_IDX", 0, 0, 4294967295)
        mode_args = ["--device", env("DEV", "udmac0d1e2"), "--eid-index", str(port),
                     "--timeout-ms", str(timeout_ms)]
        if verify:
            mode_args.append("--verify")
        if mode == "urma-ub":
            mode_args += ["--mgmt-proto", "ub"]
            if env("MGMT_ADDR"):
                mode_args += ["--mgmt-addr", env("MGMT_ADDR")]
            mode_args += ["--server"] if server else ["--client", required("PEER_EID")]
            sync_host = ""
        else:
            sync_host = "" if server else required("PEER_IP")
            mode_args += ["--mgmt-proto", "tcp"]
            mode_args += (["--server", "--bind", env("LISTEN_IP", "0.0.0.0")] if server
                          else ["--client", sync_host])
    executable = env("BIN", binary)
    if not Path(executable).is_file() or not os.access(executable, os.X_OK):
        raise ValueError(f"set BIN to an executable file (checked {executable})")
    return ["stdbuf", "-oL", "-eL", executable, *mode_args], sync_host


def round_command(base, mode, server, count, port_or_jetty, sync_host):
    if mode.startswith("rdma"):
        cmd = [*base, "-c", str(count), "-p", str(port_or_jetty)]
        if mode == "rdma-tcp" and not server:
            cmd.append(sync_host)
        return cmd
    channel_option = "--jetty-id" if mode == "urma-ub" else "--port"
    return [*base, "--connections", str(count), channel_option, str(port_or_jetty)]


def open_sync(server, host, port, timeout):
    if server:
        with socket.create_server((env("SYNC_BIND_ADDR", "0.0.0.0"), port), family=socket.AF_INET) as listener:
            listener.settimeout(timeout)
            peer, _ = listener.accept()
            return peer
    deadline = time.monotonic() + timeout
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError(f"sweep sync server unavailable at {host}:{port}")
        try:
            return socket.create_connection((host, port), timeout=min(1, remaining))
        except OSError:
            time.sleep(0.25)


def send(peer, message):
    peer.sendall((message + "\n").encode("ascii"))


def expect(reader, message):
    received = reader.readline(256).decode("ascii").rstrip("\n")
    if received != message:
        raise RuntimeError(f"expected sweep sync {message!r}, received {received!r}")


def process_listens(pid, port):
    # Confirm this process owns the socket, without connecting to its single accept slot.
    proc = Path(f"/proc/{pid}")
    address_suffix = f":{port:04X}"
    try:
        sockets = {os.readlink(fd) for fd in (proc / "fd").iterdir()}
        for name in ("tcp", "tcp6"):
            path = proc / "net" / name
            if not path.exists():
                continue
            for line in path.read_text(encoding="ascii").splitlines()[1:]:
                row = line.split()
                if row[3] == "0A" and row[1].endswith(address_suffix) and f"socket:[{row[9]}]" in sockets:
                    return True
    except FileNotFoundError:
        # The process or an fd may have exited during inspection.
        return False
    return False


def wait_ready(process, mode, port, ub_ready, deadline):
    while process.poll() is None and time.monotonic() < deadline:
        if mode == "urma-ub":
            if ub_ready.wait(0.05):
                return
        else:
            if process_listens(process.pid, port):
                return
            time.sleep(0.05)
    raise RuntimeError(f"benchmark server did not become ready (exit={process.poll()})")


def validate_result(mode, lines, count, verify):
    fields = [line.split() for line in lines if line.strip()]
    if ["receive_queue", "shared"] not in fields:
        raise RuntimeError("missing shared receive queue result; rebuild the benchmark from this revision")
    if mode.startswith("rdma"):
        counts = [row for row in fields if row[0] in ("qp_conn", "cm_conn")]
        if counts != [["qp_conn", str(count)]]:
            raise RuntimeError(f"expected one real-QP result with {count} endpoints, got {counts}")
        if not any(row[:2] == ["full", "connect"] and len(row) == 8 for row in fields):
            raise RuntimeError("missing original full connect timing row")
        return
    for stage in JETTY_STAGES:
        results = [row[1:4] for row in fields if row[0] == stage]
        if results != [[str(count), "0", "0"]]:
            raise RuntimeError(f"{stage}: expected {count} successful Jetty operations, got {results}")
    if not any(row[0] == "batch_ready_us" and len(row) == 2 for row in fields):
        raise RuntimeError("missing original batch_ready_us timing row")
    if verify and "URMA SEND/RECV verification passed" not in lines:
        raise RuntimeError("URMA SEND/RECV verification did not pass")


def run_round(cmd, mode, server, count, port, timeout, wait_seconds, verify, log, peer, token):
    lines = []
    ub_ready = threading.Event()

    def relay(stream):
        for line in stream:
            lines.append(line.rstrip("\r\n"))
            log(lines[-1])
            if line.startswith("Listening on UB control "):
                ub_ready.set()

    with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                          encoding="utf-8", errors="replace") as process:
        output = threading.Thread(target=relay, args=(process.stdout,))
        output.start()
        deadline = time.monotonic() + timeout
        try:
            if server and peer is not None:
                wait_ready(process, mode, port, ub_ready, min(deadline, time.monotonic() + wait_seconds))
                send(peer, f"ready {token}")
            status = process.wait(timeout=max(0, deadline - time.monotonic()))
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
            output.join()
    if status:
        raise RuntimeError(f"benchmark exited with status {status}")
    validate_result(mode, lines, count, verify)


def run_sweep(mode, role):
    server = role == "server"
    first = number("COUNT_MIN", 2, 1, 1000000)
    last = number("COUNT_MAX", 100, first, 1000000)
    repeat = number("REPEAT", 1, 1, 1000000)
    settle = number("SETTLE", 10, 0, 3600)
    cooldown_every = number("COOLDOWN_EVERY", 20, 0, 1000000)
    cooldown = number("COOLDOWN_S", 60, 0, 3600)
    verify = bool(number("VERIFY", 0, 0, 1)) if mode.startswith("urma") else False
    segment_bytes = number("SEGMENT_BYTES", 0, 0, 4294967295) if mode == "rdma-tcp" else 0
    default_ms = number("TIMEOUT_S", 120, 1, 3600) * 1000 if mode == "rdma-tcp" else 120000
    timeout_ms = number("TIMEOUT_MS", default_ms, 1, 3600000)
    timeout = number("RUN_TIMEOUT_S", (timeout_ms + 999) // 1000 + 120, 1, 7200)
    wait_seconds = number("SYNC_TIMEOUT_S", 300, 1, 7200)
    sync_mode = env("SYNC_MODE", "tcp")
    if sync_mode not in ("tcp", "off"):
        raise ValueError("SYNC_MODE must be tcp or off")
    sync_port = number("SYNC_PORT", {"rdma-cm": 29715, "rdma-tcp": 29615,
                       "urma-ub": 29515, "urma-tcp": 29415}[mode], 1, 65535)
    ub = mode == "urma-ub"
    total = (last - first + 1) * repeat
    cap = 4294967295 if ub else 65535
    base_id = number("BASE_JETTY_ID" if ub else "BASE_PORT", 21115 if ub else 18515, 1, cap)
    if base_id + first + total - 1 > cap:
        raise ValueError("scan exhausts the configured port or Jetty ID range")
    if not ub and sync_mode == "tcp" and base_id + first <= sync_port < base_id + first + total:
        raise ValueError("SYNC_PORT overlaps the benchmark port range")

    base_cmd, benchmark_host = benchmark_args(mode, server, timeout_ms, verify, segment_bytes)
    sync_host = env("SYNC_PEER_IP", benchmark_host)
    if sync_mode == "tcp" and not server and not sync_host:
        raise ValueError("set SYNC_PEER_IP to the server's management IP")
    if not server and sync_mode == "off":
        time.sleep(number("START_DELAY_S", 2, 0, 3600))
    repo = Path(__file__).resolve().parent.parent
    default_dir = repo / "rdma-results" if mode.startswith("rdma") else Path.home() / "cmtime_out"
    out = Path(env("OUTDIR" if mode.startswith("rdma") else "LOGDIR", default_dir))
    out.mkdir(parents=True, exist_ok=True)
    logfile = out / env("LOGFILE", env("LOGNAME", f"{mode}-{role}.log"))
    def sweep_rounds(log, peer, reader):
        index = 0
        for count in range(first, last + 1):
            for iteration in range(1, repeat + 1):
                identifier = base_id + first + index
                token = f"{count} {iteration} {identifier}"
                log(f"===== [{role}] 连接数={count} 第{iteration}/{repeat}轮 "
                    f"{'jetty' if ub else '端口'}={identifier} {time.strftime('%H:%M:%S')} =====")
                cmd = round_command(base_cmd, mode, server, count, identifier, benchmark_host)
                log(shlex.join(cmd))
                if peer is not None and not server:
                    expect(reader, f"ready {token}")
                run_round(cmd, mode, server, count, identifier, timeout, wait_seconds, verify, log, peer, token)
                if peer is not None:
                    send(peer, f"done {token}")
                    expect(reader, f"done {token}")
                log(f"----- [{role}] 连接数={count} 第{iteration}轮 ok -----")
                index += 1
                if index < total:
                    time.sleep(settle)
                    if cooldown_every and index % cooldown_every == 0:
                        time.sleep(cooldown)
        log(f"TOTAL={total} TOTAL_FAIL=0")

    with logfile.open("w", encoding="utf-8", buffering=1) as stream:
        def log(message):
            print(message, flush=True)
            print(message, file=stream)

        log(f"MODE={mode} ROLE={role} COUNTS={first}..{last} REPEAT={repeat} LOG={logfile}")
        log("RESOURCES per_host: N business endpoints, N send queues, 1 shared receive queue, 1 shared completion queue")
        log(f"SETTLE={settle}s COOLDOWN={cooldown}s/{cooldown_every} VERIFY={int(verify)} SYNC_MODE={sync_mode}")
        if mode == "rdma-tcp":
            log(f"SEGMENT_BYTES={segment_bytes}")
        if sync_mode == "off":
            sweep_rounds(log, None, None)
        else:
            log(f"Waiting for sweep rendezvous on TCP port {sync_port}")
            with open_sync(server, sync_host, sync_port, wait_seconds) as peer:
                peer.settimeout(max(timeout, wait_seconds) + settle + cooldown + 10)
                with peer.makefile("rb") as reader:
                    plan = (f"plan v1 {mode} {first} {last} {repeat} {base_id} {int(verify)} "
                            f"{settle} {cooldown_every} {cooldown}")
                    if segment_bytes:
                        plan += f" {segment_bytes}"
                    send(peer, plan)
                    expect(reader, plan)
                    sweep_rounds(log, peer, reader)


def main():
    parser = argparse.ArgumentParser(description=__doc__, usage="%(prog)s MODE server|client")
    parser.add_argument("mode", choices=MODES)
    parser.add_argument("role", choices=("server", "client"))
    args = parser.parse_args()
    try:
        run_sweep(args.mode, args.role)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
        parser.exit(1, f"sweep failed: {exc}\n")
    except KeyboardInterrupt:
        parser.exit(130, "sweep interrupted\n")


if __name__ == "__main__":
    main()
