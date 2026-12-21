#!/usr/bin/env python3
# Run inside tests/jepsen/cluster. Measure TCP's first delivery after a packet
# cut, as in decisions/peer-retransmission-bound, without an engine or quorum.

import os
import select
import socket
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, contextmanager
from pathlib import Path


SENDER = "10.77.0.1"
RECEIVER = "10.77.0.2"
TCP_RTO_MAX_MS = 44  # Linux UAPI, not always exported by Python's socket module.
TCP_ESTABLISHED = 1
CAP_MS = 1000
PROBE_RETRIES2 = 100  # Keep a capped socket alive for the whole watchdog window.
CUT_SECONDS = 20
SECOND_NS = 1_000_000_000

DROP = f"""table ip vsr_tcp_resume {{
    chain input {{
        type filter hook input priority 0; policy accept;
        ip saddr {SENDER} drop
    }}
    chain output {{
        type filter hook output priority 0; policy accept;
        ip daddr {SENDER} drop
    }}
}}
"""
HEAL = "delete table ip vsr_tcp_resume\n"


def require(condition, explanation):
    if not condition:
        raise RuntimeError(explanation)


@contextmanager
def enter(node):
    # Only the single-threaded setup enters a namespace. A socket retains its
    # namespace when the process returns to the outer one.
    with open("/proc/self/ns/net", "rb") as outer, node.open("rb") as target:
        os.setns(target.fileno(), os.CLONE_NEWNET)
        try:
            yield
        finally:
            os.setns(outer.fileno(), os.CLONE_NEWNET)


def tcp_info(sock):
    # Stable Linux UAPI prefix: tcpi_state, tcpi_retransmits, tcpi_rto (us),
    # and tcpi_unacked. The rest of struct tcp_info isn't needed.
    info = sock.getsockopt(socket.IPPROTO_TCP, socket.TCP_INFO, 28)
    rto_us = struct.unpack_from("=I", info, 8)[0]
    unacked = struct.unpack_from("=I", info, 24)[0]
    return info[0], info[2], rto_us, unacked


def confirm_ceiling(tx, label):
    if label == "capped":
        tx.setsockopt(socket.IPPROTO_TCP, TCP_RTO_MAX_MS, CAP_MS)
    cap = tx.getsockopt(socket.IPPROTO_TCP, TCP_RTO_MAX_MS)
    require(cap == CAP_MS if label == "capped" else cap > CAP_MS,
            f"{label}: unexpected retransmit ceiling {cap} ms")
    return cap


def warm_up(tx, rx, label):
    tx.sendall(b"w")
    require(rx.recv(1) == b"w", f"{label}: pre-cut byte did not arrive")
    end = time.monotonic() + 2
    while tcp_info(tx)[3] != 0:
        require(time.monotonic() < end, f"{label}: pre-cut byte was not ACKed")
        time.sleep(0.01)


def change_filter(receiver, rules):
    # The kernel commits the two-direction change atomically, between
    # starting nft and its successful exit. Keep both monotonic bounds.
    start = time.monotonic_ns()
    subprocess.run(
        ["nsenter", f"--net={receiver}", "nft", "-f", "-"],
        input=rules, text=True, check=True, timeout=4,
    )
    return start, time.monotonic_ns()


def expect_quiet(pending, seconds):
    ready, _, _ = select.select(pending, [], [], seconds)
    require(not ready, "receiver readable during the cut (data, error or EOF): "
            + ", ".join(pending[rx][0] for rx in ready))


def first_bytes(pending, deadline):
    waiting = pending.copy()
    received = {}
    while waiting:
        remaining = max(0, deadline - time.monotonic_ns()) / SECOND_NS
        ready, _, _ = select.select(waiting, [], [], remaining)
        require(ready, "no pending byte before deadline: "
                + ", ".join(label for label, _ in waiting.values()))
        for rx in ready:
            byte = rx.recv(1)
            observed = time.monotonic_ns()
            label, marker = waiting.pop(rx)
            require(byte == marker, f"{label}: expected {marker!r}, received {byte!r}")
            require(observed <= deadline, f"{label}: byte arrived after deadline")
            received[label] = observed
    return received


def ms_between(earlier, later):
    return (later - earlier) / 1_000_000


def run():
    deadline = time.monotonic_ns() + 54 * SECOND_NS  # Outer watchdog includes cluster setup.
    directory = os.environ.get("VSR_NETNS")
    require(directory, "run under tests/jepsen/cluster (VSR_NETNS is unset)")
    names = Path(directory)
    sender, receiver = names / "n1", names / "n2"
    require(len({ns.stat().st_ino for ns in (Path("/proc/self/ns/net"), sender, receiver)}) == 3,
            "run under cluster with distinct outer, sender and receiver namespaces")
    print(f"TCP resume probe: Linux {os.uname().release}", flush=True)

    with ExitStack() as sockets:
        with enter(receiver):
            listener = socket.create_server((RECEIVER, 0))
        links, pending = {}, {}
        with listener:
            listener.settimeout(3)
            for label, marker in (("uncapped", b"u"), ("capped", b"c")):
                with enter(sender):
                    tx = sockets.enter_context(socket.socket())
                    tx.settimeout(3)
                    tx.bind((SENDER, 0))
                    tx.connect(listener.getsockname())
                rx = sockets.enter_context(listener.accept()[0])
                rx.settimeout(3)
                cap = confirm_ceiling(tx, label)
                print(f"{label}: TCP_RTO_MAX_MS={cap} {tx.getsockname()} -> {rx.getsockname()}",
                      flush=True)
                warm_up(tx, rx, label)
                links[label] = tx, rx
                pending[rx] = label, marker
        # No listener remains; delivery must be on the original accepted sockets.
        with enter(sender):
            retries = Path("/proc/sys/net/ipv4/tcp_retries2")
            default = int(retries.read_text())
            budget = max(default, PROBE_RETRIES2)
            retries.write_text(f"{budget}\n")
            actual = int(retries.read_text())
            print(f"sender namespace: default tcp_retries2={default}; "
                  f"probe tcp_retries2={actual} (shared by both sockets)", flush=True)
            require(actual == budget, f"expected namespace tcp_retries2={budget}")

        cut_start, cut_done = change_filter(receiver, DROP)
        for tx, rx in links.values():
            tx.sendall(pending[rx][1])
        for label, (tx, _) in links.items():
            require(tcp_info(tx)[3] > 0, f"{label}: no unacknowledged segment after send")
        both_pending = time.monotonic_ns()
        require(both_pending + CUT_SECONDS * SECOND_NS < deadline,
                "not enough time for the full cut")
        expect_quiet(pending, CUT_SECONDS)

        during = {}
        for label, (tx, rx) in links.items():
            state, retries, rto_us, unacked = tcp_info(tx)
            require(state == tcp_info(rx)[0] == TCP_ESTABLISHED and retries > 0 and unacked > 0,
                    f"{label}: not an established, retransmitting connection at the end of the cut "
                    f"(sender state={state}, retries={retries}, unacked={unacked})")
            during[label] = retries, rto_us, unacked

        # The receiver waits even during the heal transaction, so neither its
        # completion nor any test sleep can postpone first-byte observation.
        expect_quiet(pending, 0)
        with ThreadPoolExecutor(max_workers=1) as pool:
            release = pool.submit(change_filter, receiver, HEAL)
            try:
                received = first_bytes(pending, deadline)
            finally:
                heal_start, heal_done = release.result()
        require(heal_start - both_pending >= CUT_SECONDS * SECOND_NS, "cut was too short")
        for label, (tx, rx) in links.items():
            require(received[label] >= heal_start, f"{label}: byte observed before heal")
            require(tcp_info(tx)[0] == tcp_info(rx)[0] == TCP_ESTABLISHED,
                    f"{label}: original connection is no longer established")

        print(f"observed cut duration ms: [{ms_between(cut_done, heal_start):.3f}, "
              f"{ms_between(cut_start, heal_done):.3f}]; "
              f"heal commit window ms: {ms_between(heal_start, heal_done):.3f}")
        for label, (_, rx) in links.items():
            retries, rto_us, unacked = during[label]
            stamp = received[label]
            print(f"{label}: at end of cut retries={retries} rto_us={rto_us} unacked={unacked}; "
                  f"received pending byte {pending[rx][1]!r} on original connection "
                  f"{rx.getpeername()} -> {rx.getsockname()}; heal-to-first-byte ms: "
                  f"[{max(0, ms_between(heal_done, stamp)):.3f}, "
                  f"{ms_between(heal_start, stamp):.3f}]")


if __name__ == "__main__":
    try:
        run()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        sys.exit(f"TCP resume probe failed: {error}")
