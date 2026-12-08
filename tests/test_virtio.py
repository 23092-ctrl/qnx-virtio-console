"""Tests of devc-virtio-console and qnx-ga on QNX 8.0, run from the host.

QNX runs as the libvirt session domain `qnx` (scripts/qnx-libvirt.xml) with the driver and the
agent started by scripts/start-guest.sh. The data-path tests use the port org.example.test,
whose host end is ~/qnx-vm/test-port.sock; the agent tests go through libvirt's own channel
with the standard virsh commands.

    python3 -m pytest tests/ -v
"""
import os
import socket
import statistics
import subprocess
import time

import pytest

PORT = "/dev/virtio-ports/org.example.test"
HOST_SOCK = os.path.expanduser("~/qnx-vm/test-port.sock")
SSH = ["ssh", "-o", "LogLevel=ERROR", "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
       "-p", "2222", "root@localhost"]


def qnx(cmd, timeout=60):
    return subprocess.run(SSH + [cmd], capture_output=True, text=True, timeout=timeout).stdout


def qnx_bg(cmd):
    return subprocess.Popen(SSH + [cmd], stdout=subprocess.PIPE, text=True)


def virsh(*args):
    r = subprocess.run(["virsh", "-c", "qemu:///session", *args], capture_output=True, text=True, timeout=30)
    return r.returncode, r.stdout + r.stderr


def stream(seed, n):
    """The same xorshift32 byte stream as vport-test.c."""
    x, out = (seed | 1) & 0xFFFFFFFF, bytearray(n)
    for i in range(n):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        out[i] = x & 0xFF
    return bytes(out)


@pytest.fixture
def host():
    s = socket.socket(socket.AF_UNIX)
    s.connect(HOST_SOCK)
    s.settimeout(20)
    time.sleep(0.2)
    yield s
    s.close()
    time.sleep(0.2)


# ---- driver ------------------------------------------------------------------------------------

def test_ports_published_with_names():
    out = qnx("ls /dev/virtio-ports; cat /dev/virtio-ports/.status")
    assert "org.qemu.guest_agent.0" in out and "org.example.test" in out
    assert "multiport" in qnx("cat /tmp/vc.log")
    assert "interrupts" in out


def test_guest_to_host_integrity(host):
    n = 2 * 1024 * 1024
    p = qnx_bg(f"/tmp/vport-test send {PORT} {n} 7")
    got = bytearray()
    while len(got) < n:
        chunk = host.recv(65536)
        assert chunk, "port closed early"
        got += chunk
    out = p.communicate(timeout=30)[0]
    assert bytes(got) == stream(7, n)
    print("\n   QNX:", out.strip())


def test_host_to_guest_integrity(host):
    n = 2 * 1024 * 1024
    p = qnx_bg(f"/tmp/vport-test recv {PORT} {n} 11")
    time.sleep(0.5)
    host.sendall(stream(11, n))
    out = p.communicate(timeout=60)[0]
    assert "0 mismatched" in out, out
    print("\n   QNX:", out.strip())


def test_round_trip_latency(host):
    count = 300
    p = qnx_bg(f"/tmp/vport-test echo {PORT} {count}")
    time.sleep(0.5)
    rtts = []
    for i in range(count):
        t = time.perf_counter()
        host.sendall(bytes([i & 0xFF]))
        assert host.recv(1) == bytes([i & 0xFF])
        rtts.append((time.perf_counter() - t) * 1e6)
    p.communicate(timeout=10)
    rtts.sort()
    print(f"\n   host -> QNX -> host, 1 byte: median {statistics.median(rtts):.0f} us, "
          f"p99 {rtts[int(0.99 * (count - 1))]:.0f} us")
    assert statistics.median(rtts) < 20000  # interrupt driven: far below the 100 ms timer


def test_poll_times_out_then_reports_input(host):
    assert qnx(f"/tmp/vport-test poll {PORT} 300").strip() == "timeout"
    p = qnx_bg(f"/tmp/vport-test poll {PORT} 5000")
    time.sleep(1.0)
    host.sendall(b"wake")
    assert p.communicate(timeout=10)[0].strip() == "input 4"


def test_nonblocking_read_on_empty_port():
    assert qnx(f"/tmp/vport-test nonblock {PORT}").strip() == "EAGAIN"


def test_blocked_read_interrupted_by_a_signal():
    assert qnx(f"/tmp/vport-test eintr {PORT}").strip() == "EINTR"


def test_guest_opens_are_counted_and_reported():
    p = qnx_bg(f"/tmp/vport-test poll {PORT} 3000")
    time.sleep(1.0)
    status = qnx("cat /dev/virtio-ports/.status")
    p.communicate(timeout=10)
    line = next(l for l in status.splitlines() if "org.example.test" in l)
    assert "guest opens 1" in line
    after = next(l for l in qnx("cat /dev/virtio-ports/.status").splitlines() if "org.example.test" in l)
    assert "guest opens 0" in after


# ---- guest agent, through libvirt ----------------------------------------------------------------

def test_libvirt_sees_the_agent_connected():
    _, xml = virsh("dumpxml", "qnx")
    assert "name='org.qemu.guest_agent.0' state='connected'" in xml


def test_agent_ping_and_sync():
    assert virsh("qemu-agent-command", "qnx", '{"execute":"guest-ping"}')[1].strip() == '{"return":{}}'
    assert virsh("qemu-agent-command", "qnx", '{"execute":"guest-sync","arguments":{"id":123}}')[1].strip() \
        == '{"return":123}'


def test_guestinfo_reports_qnx():
    rc, out = virsh("guestinfo", "qnx", "--os", "--hostname", "--filesystem")
    assert rc == 0
    assert "os.pretty-name      : QNX 8.0.0" in out
    assert "hostname            : boat" in out
    assert "fstype         : qnx6" in out


def test_domifaddr_from_the_agent():
    rc, out = virsh("domifaddr", "qnx", "--source", "agent")
    assert rc == 0 and "10.0.2.15/24" in out and "52:54:00" in out


def test_domtime_matches_the_host():
    rc, out = virsh("domtime", "qnx")
    assert rc == 0
    assert abs(int(out.split(":")[1]) - time.time()) < 5


def test_guest_exec_runs_a_command_on_qnx():
    import json, base64
    rc, out = virsh("qemu-agent-command", "qnx",
                    '{"execute":"guest-exec","arguments":{"path":"uname","arg":["-a"],"capture-output":true}}')
    pid = json.loads(out)["return"]["pid"]
    time.sleep(0.5)
    rc, out = virsh("qemu-agent-command", "qnx", json.dumps({"execute": "guest-exec-status", "arguments": {"pid": pid}}))
    st = json.loads(out)["return"]
    assert st["exited"] and st["exitcode"] == 0
    assert base64.b64decode(st["out-data"]).decode().startswith("QNX boat 8.0.0")


def test_unknown_command_is_rejected_like_qemu_ga():
    rc, out = virsh("qemu-agent-command", "qnx", '{"execute":"guest-fsfreeze-freeze"}')
    assert rc != 0 and "has not been found" in out


def test_power_off_is_refused_honestly():
    rc, out = virsh("shutdown", "qnx", "--mode", "agent")
    assert rc != 0 and "QNX can only reboot" in out
