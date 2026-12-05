"""Exercise the installed coordinator, controller and watcher against local SSE."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import queue
import select
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time


def until(predicate, diagnosis, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        result = predicate()
        if result:
            return result
        time.sleep(0.02)
    raise AssertionError(diagnosis())


class Client:
    def __init__(self, cli, root, env, name, options, cleanup):
        self.output = root / (name + ".out")
        self.errors = root / (name + ".err")
        self.serial = 0
        with self.output.open("w") as output, self.errors.open("w") as errors:
            self.process = subprocess.Popen([cli, *options], stdin=subprocess.PIPE, text=True,
                                            stdout=output, stderr=errors, env=env)
        cleanup.callback(self.close)
        self.view()

    def close(self):
        if self.process.poll() is None:
            self.process.terminate()
            self.process.wait(timeout=8)
        self.process.stdin.close()

    def rows(self):
        data = self.output.read_text()
        return [json.loads(line) for line in data.split("\n")[:-1]]

    def debug(self):
        return (self.process.poll(), self.errors.read_text(), self.output.read_text()[-8000:])

    def view(self, predicate=lambda row: True):
        return until(lambda: next((row for row in reversed(self.rows())
                     if row.get("type") == "replacement" and predicate(row)), None), self.debug)

    def input(self, text):
        self.serial += 1
        self.process.stdin.write(text + "\n")
        self.process.stdin.flush()
        return self.serial

    def command(self, text, result=0):
        return self.result(self.input(text), result)

    def result(self, serial, result=0):
        serial = str(serial)
        row = until(lambda: next((row for row in self.rows()
                    if row.get("type") == "command-result" and row["input"] == serial), None), self.debug)
        assert row["result"] == result, (serial, row, self.debug())
        return serial

    def private(self, serial, kind):
        return until(lambda: next((row for row in self.rows()
                     if row.get("type") == kind and row["input"] == serial), None), self.debug)

    def quit(self):
        self.input("/quit")
        assert self.process.wait(timeout=8) == 0, self.debug()

    def eof(self):
        self.process.stdin.close()
        assert self.process.wait(timeout=8) == 0, self.debug()


class Packet:
    def __init__(self, frame):
        assert frame[:4] == b"CGL1", frame[:4]
        self.frame = frame
        self.kind, self.lane = frame[4:6]
        self.runtime, self.sender, self.wire, self.reply = struct.unpack_from(">QQQQ", frame, 6)
        start = 79 + frame[78]
        self.session = frame[79:start]
        size = struct.unpack_from(">I", frame, start)[0]
        self.body = frame[start + 4:]
        assert len(self.body) == size

    def command(self, lane, wire, payload):
        return self.request(2, lane, wire, 0, payload)

    def request(self, kind, lane, wire, reply, payload=b""):
        frame = self.frame[:4] + bytes([kind, lane]) + self.frame[6:22]
        frame += struct.pack(">QQ", wire, reply) + self.frame[38:79] + self.session
        return Packet(frame + struct.pack(">I", len(payload)) + payload)


def exact(stream, size):
    data = bytearray()
    while len(data) < size:
        chunk = stream.recv(size - len(data))
        if not chunk:
            raise EOFError()
        data.extend(chunk)
    return bytes(data)


class Relay:
    def __init__(self, path, server, cleanup):
        self.path = path
        self.server = server
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(path))
        self.listener.listen()
        self.listener.settimeout(0.1)
        self.stop = threading.Event()
        self.disconnect = threading.Event()
        self.fault = None
        self.packets = []
        self.injected = queue.SimpleQueue()
        self.failure = None
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        cleanup.callback(self.close)

    def close(self):
        self.stop.set()
        self.thread.join(timeout=5)
        self.listener.close()
        assert not self.thread.is_alive()
        if self.failure:
            raise self.failure

    def drop(self, direction, predicate, resume=None):
        return self.intercept(direction, predicate, resume, disconnect=True)

    def hold(self, direction, predicate, resume):
        return self.intercept(direction, predicate, resume, disconnect=False)

    def intercept(self, direction, predicate, resume, disconnect):
        assert self.fault is None
        hit = []
        self.fault = (direction, predicate, hit, resume, disconnect)
        return hit

    @staticmethod
    def send(destination, packet):
        destination.sendall(struct.pack(">I", len(packet.frame)) + packet.frame)

    def run(self):
        try:
            while not self.stop.is_set():
                try:
                    client, _ = self.listener.accept()
                except TimeoutError:
                    continue
                with client, socket.socket(socket.AF_UNIX) as server:
                    server.settimeout(1)
                    client.settimeout(1)
                    try:
                        server.connect(str(self.server))
                        client.sendall(exact(server, 8))
                        resume = self.forward(client, server)
                    except (EOFError, ConnectionError, FileNotFoundError):
                        resume = None
                while resume is not None and not self.stop.is_set() and not resume.wait(0.05):
                    pass
        except Exception as error:
            self.failure = error

    def forward(self, client, server):
        held = None
        while not self.stop.is_set():
            if self.disconnect.is_set():
                self.disconnect.clear()
                return None
            if held is not None and held[2].is_set():
                self.send(held[0], held[1])
                held = None
            while not self.injected.empty():
                injected = self.injected.get_nowait()
                self.packets.append((True, injected))
                self.send(server, injected)
            sources, _, _ = select.select([client, server], [], [], 0.02)
            for source in sources:
                outbound = source is client
                destination = server if outbound else client
                prefix = exact(source, 4)
                packet = Packet(exact(source, struct.unpack(">I", prefix)[0]))
                self.packets.append((outbound, packet))
                fault = self.fault
                if fault and outbound == fault[0] and fault[1](packet):
                    self.fault = None
                    fault[2].append(packet)
                    if fault[4]:
                        return fault[3]
                    assert held is None
                    held = (destination, packet, fault[3])
                    continue
                destination.sendall(prefix + packet.frame)
        return None

    def matching(self, outbound, predicate):
        return [packet for sent, packet in self.packets if outbound == sent and predicate(packet)]


def job_request(packet, opcode):
    return packet.kind == 2 and len(packet.body) == 25 and packet.body[0] == opcode


def final_for(packet, request):
    return packet.kind == 3 and packet.lane == request.lane and packet.reply == request.wire and packet.body[4] == 2


def expect_final(relay, request, code):
    reply = until(lambda: next(iter(relay.matching(False, lambda packet:
                  final_for(packet, request))), None), lambda: relay.failure)
    assert len(reply.body) == 21 and struct.unpack_from(">i", reply.body)[0] == code
    return reply


def policy_body(view, decision):
    session, node, ordinal, nonce, *_ = view["policies"][0]
    target = session.encode()
    return (struct.pack(">BQQI", 3, int(view["generation"]), int(view["sequence"]), len(target))
            + target + struct.pack(">QHQB", int(node), ordinal, int(nonce), decision))


def held_detail(relay, controller, nonce):
    cutoff = len(relay.packets)
    resume = threading.Event()
    withheld = relay.hold(True, lambda packet: packet.kind == 4 and any(
        not sent and previous.kind == 3 and previous.wire == packet.reply and len(previous.body) > 21
        for sent, previous in relay.packets[cutoff:]), resume)
    serial = controller.command("/job-approval " + nonce)
    detail = controller.private(serial, "job-approval")
    until(lambda: withheld, controller.debug)
    request = next(packet for sent, packet in relay.packets[cutoff:] if sent and job_request(packet, 12))
    return serial, detail, request, withheld[0], resume, cutoff


def delivered(relay, cutoff, request):
    traffic = relay.packets[cutoff:]
    finals = {packet.wire for sent, packet in traffic if not sent and final_for(packet, request)}
    acks = {packet.wire for sent, packet in traffic
            if sent and packet.kind == 4 and packet.lane == request.lane and packet.reply in finals}
    return any(not sent and packet.kind == 3 and packet.lane == request.lane and packet.reply in acks
               for sent, packet in traffic)


build = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(dir=build, prefix="r11-") as temporary, contextlib.ExitStack() as cleanup:
    root = Path(temporary)
    prefix = root / "install"
    subprocess.run(["cmake", "--install", build, "--prefix", prefix], check=True, stdout=subprocess.DEVNULL)
    cli = prefix / "bin" / "cog"
    env = {key: value for key, value in os.environ.items()
           if not key.startswith("COG_") and key not in ("LD_PRELOAD", "LD_LIBRARY_PATH")}
    env.update(HOME=temporary, XDG_STATE_HOME=str(root / "state"), R11_KEY="fixture-only")
    job_command = "printf 'private-result-only'; printf once >> launches; while test ! -f release; do sleep 0.02; done"
    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            requests.append(request)
            last = request["messages"][-1]
            delta, finish = {"content": "Reply while the helper runs"}, "stop"
            if last.get("content") == "Start one background fixture":
                delta = {"tool_calls": [{"index": 0, "id": "launch", "type": "function",
                    "function": {"name": "start_background", "arguments": json.dumps({"command": job_command})}}]}
                finish = "tool_calls"
            elif last.get("content") == "Check the completed fixture":
                receipt = next(json.loads(message["content"]) for message in request["messages"]
                               if message.get("tool_call_id") == "launch")
                delta = {"tool_calls": [{"index": 0, "id": "query", "type": "function",
                    "function": {"name": "background_status", "arguments": json.dumps({"job_id": receipt["job_id"]})}}]}
                finish = "tool_calls"
            elif last.get("tool_call_id") == "launch":
                delta = {"content": "Launch accepted" if "job_id" in last["content"] else "Launch declined"}
            elif last.get("tool_call_id") == "query":
                assert "private-result-only" in last["content"], last
                delta = {"content": "Job data received"}
            body = ("data: " + json.dumps({"choices": [{"index": 0, "delta": delta,
                    "finish_reason": finish}]}) + "\n\ndata: [DONE]\n\n").encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    http = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=http.serve_forever, daemon=True).start()
    cleanup.callback(http.server_close)
    cleanup.callback(http.shutdown)
    def close_server(server):
        if server.poll() is None:
            server.terminate()
            server.wait(timeout=10)

    def start_server(name, options):
        sock = root / (name + "-ui")
        diagnostic = root / (name + "-server.err")
        with diagnostic.open("w") as stderr:
            server = subprocess.Popen([cli, "--headless", "--socket", sock, "--session", name,
                "--store", root / "store", *options],
                env=env, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=stderr)
        cleanup.callback(close_server, server)
        until(sock.exists, diagnostic.read_text)
        return server, sock, diagnostic

    provider_options = ["--endpoint", "openai.chat-completions", "--base-url",
                        f"http://localhost:{http.server_port}/v1", "--model", "fixture",
                        "--credential-ref", "env:R11_KEY"]
    job_options = [*provider_options, "--job-timeout-ms", "25000",
                   "--max-jobs", "2", "--job-output-bytes", "128"]
    server, sock, diagnostic = start_server("job", [*job_options, "--workspace", root,
        "--tool-policy", "ask", "--max-turn-ms", "5000"])
    incompatible = subprocess.run([cli, "--watch", sock, "--job-control"], env=env,
                                   input="", text=True, capture_output=True, timeout=5)
    assert incompatible.returncode != 0
    watcher_relay = Relay(root / "watch-relay", sock, cleanup)
    watcher = Client(cli, root, env, "watch", ["--watch", watcher_relay.path], cleanup)
    relay = Relay(root / "relay", sock, cleanup)
    attach = ["--attach", "--socket", relay.path, "--job-control"]
    controller = Client(cli, root, env, "control", attach, cleanup)
    controller.command("Start one background fixture")
    proposal = controller.view(lambda row: row["policies"] and row["policies"][0][-1] == "start_background")
    nonce = proposal["policies"][0][3]
    watcher.view(lambda row: row["policies"])
    controller.command("/allow " + nonce, -16)
    watcher.command("/job-approval " + nonce, -16)
    watcher_identity = until(lambda: next(iter(watcher_relay.matching(True, lambda packet:
                             packet.kind == 5)), None), watcher.debug)
    observation = (int(proposal["generation"]), int(proposal["sequence"]))
    copied = watcher_identity.command(1, 1001, struct.pack(">BQQQ", 12, *observation, int(nonce)))
    watcher_relay.injected.put(copied)
    expect_final(watcher_relay, copied, -16)
    assert not (root / "launches").exists()
    assert "private-result-only" not in watcher.output.read_text()
    _, detail, anchor, _, release_ack, _ = held_detail(relay, controller, nonce)
    assert json.loads(detail["data"]) == {"command": job_command}
    early_allow = anchor.command(1, 1003, policy_body(proposal, 2))
    relay.injected.put(early_allow)
    early_result = expect_final(relay, early_allow, -16)
    assert len(early_result.body) == 21
    assert not (root / "launches").exists()
    release_ack.set()
    controller.command("/allow " + nonce)
    accepted = controller.view(lambda row: any(item[0] != "0" and item[3] == "Launch accepted" for item in row["items"]))
    receipt = next(json.loads(item[3]) for item in accepted["items"] if item[3].startswith('{"job_id"'))
    token = receipt["job_id"]
    assert receipt["state"] == "accepted"
    assert (root / "launches").read_text() == "once"
    for opcode, lane, wire in [(10, 1, 1004), (11, 10, 1005)]:
        copied = watcher_identity.command(lane, wire, struct.pack(">BQQQ",
            opcode, int(accepted["generation"]), int(accepted["sequence"]), int(token[4:], 16)))
        watcher_relay.injected.put(copied)
        expect_final(watcher_relay, copied, -16)
    before = len(requests)
    pre_admission = relay.drop(True, lambda packet: job_request(packet, 10))
    serial = controller.command("/job-status " + token)
    assert json.loads(controller.private(serial, "job-status")["data"])["state"] == "running"
    assert len(pre_admission) == 1
    sent = pre_admission[0]
    assert len(relay.matching(True, lambda packet: packet.frame == sent.frame)) == 2
    assert len(relay.matching(False, lambda packet: final_for(packet, sent))) == 1
    assert len(requests) == before
    controller.command("Continue while helper runs")
    controller.view(lambda row: any(item[3] == "Reply while the helper runs" for item in row["items"]))
    controller.eof()
    watcher.command("/job-status " + token, -16)
    watcher.command("/job-cancel " + token, -16)
    # The controller lease, rather than the job, has a reconnect grace window.
    time.sleep(3.2)
    controller = Client(cli, root, env, "later", attach, cleanup)
    # Drop the first status result after admission. Stop/wait must reuse the
    # exact request and return the immutable private bytes.
    cutoff = len(relay.packets)
    post_admission = relay.drop(False, lambda packet: packet.kind == 3 and len(packet.body) > 21)
    serial = controller.command("/job-status " + token)
    assert json.loads(controller.private(serial, "job-status")["data"])["state"] == "running"
    assert len(post_admission) == 1
    queries = [packet for sent, packet in relay.packets[cutoff:] if sent and job_request(packet, 10)]
    assert len(queries) == 2 and queries[0].frame == queries[1].frame
    returned = [packet for sent, packet in relay.packets[cutoff:]
                if not sent and final_for(packet, queries[0])]
    assert len(returned) >= 2 and all(packet.frame == returned[0].frame for packet in returned)
    until(lambda: delivered(relay, cutoff, queries[0]), controller.debug)
    # Drop the ACK after the private status was rendered. The replay must
    # reissue the original ACK without printing the data a second time.
    cutoff = len(relay.packets)
    def status_ack(packet):
        traffic = relay.packets[cutoff:]
        queries = [previous for sent, previous in traffic if sent and job_request(previous, 10)]
        return packet.kind == 4 and any(not sent and previous.wire == packet.reply and
            any(final_for(previous, query) for query in queries) for sent, previous in traffic)

    missing_ack = relay.drop(True, status_ack)
    serial = controller.command("/job-status " + token)
    until(lambda: missing_ack and len(relay.matching(True, lambda packet:
          packet.frame == missing_ack[0].frame)) >= 2, controller.debug)
    assert sum(row.get("type") == "job-status" and row["input"] == serial for row in controller.rows()) == 1
    controller.command("/job-status job-ffffffffffffffff", -4)
    cutoff = len(relay.packets)
    def cancel_ack_result(packet):
        return packet.kind == 3 and packet.lane == 10 and any(
            sent and previous.kind == 4 and previous.wire == packet.reply
            for sent, previous in relay.packets[cutoff:])

    missing_ack_result = relay.drop(False, cancel_ack_result)
    serial = controller.command("/job-cancel " + token)
    until(lambda: missing_ack_result and len(relay.matching(False, lambda packet:
          packet.frame == missing_ack_result[0].frame)) >= 2, controller.debug)
    cancels = [packet for sent, packet in relay.packets[cutoff:] if sent and job_request(packet, 11)]
    assert len(cancels) == 2 and cancels[0].frame == cancels[1].frame
    assert sum(row.get("type") == "command-result" and row["input"] == serial for row in controller.rows()) == 1
    controller.command("/job-cancel " + token)
    deadline = time.monotonic() + 5
    while True:
        serial = controller.command("/job-status " + token)
        status = json.loads(controller.private(serial, "job-status")["data"])
        if status["state"] == "cancelled":
            assert "private-result-only" in status["text"]
            break
        assert time.monotonic() < deadline, status
        time.sleep(0.04)
    assert (root / "launches").read_text() == "once"
    controller.command("Check the completed fixture")
    visible = controller.view(lambda row: row["policies"] and row["policies"][0][-1] == "background_status")
    controller.command("/allow " + visible["policies"][0][3])
    watcher.view(lambda row: any(item[3] == "Job data received" for item in row["items"]))
    assert "Background job status recorded" in watcher.output.read_text()
    assert "private-result-only" not in watcher.output.read_text()
    fresh_relay = Relay(root / "fresh-relay", sock, cleanup)
    fresh = Client(cli, root, env, "fresh", ["--watch", fresh_relay.path], cleanup)
    assert "Background job status recorded" in fresh.output.read_text()
    assert "private-result-only" not in fresh.output.read_text()
    snapshot = next(iter(fresh_relay.matching(False, lambda packet: packet.kind == 25)))
    assert b"Background job status recorded" in snapshot.body and b"private-result-only" not in snapshot.body
    fresh.quit()
    # A decision that clears a proposal while its detail ACK is in flight
    # cannot leave the old lease able to consent to that or a new proposal.
    controller.command("Start one background fixture")
    replaced = controller.view(lambda row: row["policies"] and row["policies"][0][-1] == "start_background"
                               and row["policies"][0][3] != nonce)
    replaced_nonce = replaced["policies"][0][3]
    serial, _, anchor, stale_ack, send_late, cutoff = held_detail(relay, controller, replaced_nonce)
    decline = anchor.command(1, 1006, policy_body(replaced, 1))
    relay.injected.put(decline)
    expect_final(relay, decline, 0)
    watcher.view(lambda row: any(item[3] == "Launch declined" for item in row["items"]))
    send_late.set()
    until(lambda: next((row for row in controller.rows() if row.get("type") == "command-result"
                        and row["input"] == serial and row["result"] == -16), None), controller.debug)
    retirement = until(lambda: next((packet for sent, packet in relay.packets[cutoff:]
                       if not sent and packet.kind == 3 and packet.body[4] == 3), None), controller.debug)
    assert retirement.reply == stale_ack.wire and len(retirement.body) == 21
    controller.command("/allow " + replaced_nonce, -16)
    serial = controller.command("/job-status " + token)
    assert json.loads(controller.private(serial, "job-status")["data"])["state"] == "cancelled"
    replacement = next(packet for sent, packet in reversed(relay.packets)
                       if sent and job_request(packet, 10))
    assert anchor.sender != replacement.sender
    assert (root / "launches").read_text() == "once"

    # The foreground turn deadline also expires its policy authority.
    controller.command("Start one background fixture")
    expiring = controller.view(lambda row: row["policies"] and row["policies"][0][-1] == "start_background"
                              and row["policies"][0][3] not in (nonce, replaced_nonce))
    expiring_nonce = expiring["policies"][0][3]
    serial, _, anchor, stale_ack, send_late, cutoff = held_detail(relay, controller, expiring_nonce)
    watcher.view(lambda row: not row["policies"] and int(row["sequence"]) > int(expiring["sequence"]))
    late_allow = anchor.command(1, 1007, policy_body(expiring, 2))
    relay.injected.put(late_allow)
    expect_final(relay, late_allow, -9)
    send_late.set()
    until(lambda: next((row for row in controller.rows() if row.get("type") == "command-result"
                        and row["input"] == serial and row["result"] == -16), None), controller.debug)
    retirement = until(lambda: next((packet for sent, packet in relay.packets[cutoff:]
                       if not sent and packet.kind == 3 and packet.body[4] == 3), None), controller.debug)
    assert retirement.reply == stale_ack.wire and len(retirement.body) == 21
    assert (root / "launches").read_text() == "once"
    assert server.wait(timeout=10) != 0 and "timeout" in diagnostic.read_text(), diagnostic.read_text()

    # A capable client dispatches no job command to a profile that declines
    # HELLO v2, including an older endpoint that sends no application reply.
    legacy, sock, diagnostic = start_server("legacy", ["--mock"])
    legacy_relay = Relay(root / "legacy-relay", sock, cleanup)
    attachment = [cli, "--attach", "--socket", legacy_relay.path, "--job-control", "--reconnect-ms", "500"]
    for silent in (False, True):
        cutoff = len(legacy_relay.packets)
        if silent:
            legacy_relay.hold(True, lambda packet: packet.kind == 1, threading.Event())
        process = subprocess.run(attachment, input="/job-status " + token + "\n", text=True,
                                 capture_output=True, env=env, timeout=7)
        assert process.returncode != 0 and "unsupported" in process.stderr, process
        outgoing = [packet for sent, packet in legacy_relay.packets[cutoff:] if sent]
        assert outgoing and all(packet.kind == 1 and packet.body[:2] == b"\x02\x01" for packet in outgoing)
    legacy_client = Client(cli, root, env, "legacy-client", ["--attach", sock], cleanup)
    legacy_client.command("ordinary v1 prompt")
    legacy_client.view(lambda row: any(item[1] == 2 and item[0] != "0" for item in row["items"]))
    legacy_client.command("/shutdown")
    legacy_client.quit()
    assert legacy.wait(timeout=10) == 0, diagnostic.read_text()

    # Hold one installed QUERY, exhaust the ordinary receipt arena, and
    # service CANCEL under the same lease using its reserved lane.
    workspace = root / "pressure"
    workspace.mkdir()
    pressure, sock, diagnostic = start_server("pressure", [*job_options,
        "--workspace", workspace, "--tool-policy", "allow"])
    pressured_relay = Relay(root / "pressure-relay", sock, cleanup)
    attach = ["--attach", "--socket", pressured_relay.path, "--job-control"]
    controller = Client(cli, root, env, "pressure-client", attach, cleanup)
    controller.command("Start one background fixture")
    accepted = controller.view(lambda row: any(item[0] != "0" and item[3] == "Launch accepted" for item in row["items"]))
    token = next(json.loads(item[3])["job_id"] for item in accepted["items"] if item[3].startswith('{"job_id"'))
    until(lambda: (workspace / "launches").exists(), controller.debug)
    cutoff = len(pressured_relay.packets)
    held = pressured_relay.hold(False, lambda packet: packet.kind == 3 and len(packet.body) > 21,
                               threading.Event())
    serial = controller.input("/job-status " + token)
    until(lambda: held, controller.debug)
    original = next(packet for sent, packet in pressured_relay.packets[cutoff:]
                    if sent and job_request(packet, 10))
    assert json.loads(held[0].body[34:])["state"] == "running"
    prefix = original.body[:17]
    for wire in range(2000, 2064):
        query = original.command(1, wire, prefix + struct.pack(">Q", 0xffffffffffffffff))
        pressured_relay.injected.put(query)
    expect_final(pressured_relay, query, -17)
    cancellable = len(pressured_relay.packets)
    controller.command("/job-cancel " + token)
    cancel = next(packet for sent, packet in pressured_relay.packets[cancellable:]
                  if sent and job_request(packet, 11))
    until(lambda: delivered(pressured_relay, cancellable, cancel), controller.debug)

    # Reclaim one probe receipt, then observe the job's committed terminal
    # state while the installed request still retains its old running result.
    first_query = original.command(1, 2000, prefix + struct.pack(">Q", 0xffffffffffffffff))
    first_reply = expect_final(pressured_relay, first_query, -4)
    for wire in range(2100, 2120):
        ack_cutoff = len(pressured_relay.packets)
        ack = original.request(4, 1, 10000 + wire, first_reply.wire)
        pressured_relay.injected.put(ack)
        until(lambda: any(not sent and packet.kind == 3 and packet.reply == ack.wire
                          for sent, packet in pressured_relay.packets[ack_cutoff:]), controller.debug)
        probe = original.command(1, wire, original.body)
        pressured_relay.injected.put(probe)
        first_reply = until(lambda: next(iter(pressured_relay.matching(False, lambda packet:
                            final_for(packet, probe))), None), controller.debug)
        status = json.loads(first_reply.body[34:])
        if status["state"] == "cancelled":
            break
        time.sleep(0.02)
    assert status["state"] == "cancelled", status
    pressured_relay.disconnect.set()
    serial = controller.result(serial)
    assert json.loads(controller.private(serial, "job-status")["data"])["state"] == "running"
    replay = pressured_relay.matching(False, lambda packet: final_for(packet, original))
    assert len(replay) >= 2 and all(packet.frame == held[0].frame for packet in replay)
    controller.eof()
    time.sleep(3.2)

    # A second live job is cancelled and checkpointed by server shutdown.
    controller = Client(cli, root, env, "pressure-later", attach, cleanup)
    controller.command("Start one background fixture")
    accepted = controller.view(lambda row: sum(item[0] != "0" and item[3] == "Launch accepted" for item in row["items"]) == 2)
    token = next(json.loads(item[3])["job_id"] for item in reversed(accepted["items"])
                 if item[3].startswith('{"job_id"'))
    until(lambda: (workspace / "launches").read_text() == "onceonce", controller.debug)
    controller.command("/shutdown")
    controller.quit()
    assert pressure.wait(timeout=10) == 0, diagnostic.read_text()
    resumed = subprocess.run([cli, "--resume", "pressure", "--store", root / "store",
        *job_options, "--workspace", workspace, "--tool-policy", "allow"],
        input="/job-status " + token + "\n/quit\n", text=True, env=env, capture_output=True, timeout=10)
    assert resumed.returncode == 0 and '"state":"cancelled"' in resumed.stdout, resumed
