#!/usr/bin/env python3
"""Actual installed-role local root, watch and controller join; no substitutes."""
from pathlib import Path
import json
import os
import signal
import subprocess
import sys
import tempfile
import time


def wait_for(predicate, processes, seconds=6):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        value = predicate()
        if value:
            return value
        for process in processes:
            if process.poll() is not None:
                raise AssertionError(f"premature process exit: {process.args[1]} {process.returncode}")
        time.sleep(0.01)
    raise AssertionError("bounded local join timed out")


def replacements(path):
    records = []
    for line in path.read_text().splitlines(keepends=True):
        if not line.endswith("\n"):
            continue
        value = json.loads(line)
        if value.get("type") == "replacement":
            records.append(value)
    return records


def receipt(path, serial):
    for line in path.read_text().splitlines(keepends=True):
        if line.endswith("\n"):
            record = json.loads(line)
            if record.get("type") == "command-result" and record["input"] == str(serial):
                return record
    return None


def completed(path, prompt):
    for view in reversed(replacements(path)):
        items = view["items"]
        if len(items) >= 2 and items[-2][3] == prompt and items[-1][1:3] == [2, 0]:
            return view
    return None


def main():
    executable = Path(sys.argv[1]).resolve()
    build = Path(sys.argv[2]).resolve()
    structured = sys.argv[3:] == ["json"]
    mode = ["--attach-json"] if structured else []
    scratch = build / "tmp"
    scratch.mkdir(exist_ok=True)
    env = dict(os.environ, TMPDIR=str(scratch))
    processes, streams = [], []
    with tempfile.TemporaryDirectory(prefix="local-", dir=scratch) as directory:
        root = Path(directory)
        workspace = root / "ws"
        workspace.mkdir()
        config = root / "launch.conf"
        config.write_text("workspace.root = " + str(root) + "\nstore.directory = " + str(root / "unused") + "\n")
        env["COG_WORKSPACE"] = str(workspace)
        socket = workspace / ".cog.sock"
        def start(name, arguments):
            output, diagnostic = root / (name + ".out"), root / (name + ".err")
            out, err = output.open("wb"), diagnostic.open("wb")
            streams.extend([out, err])
            process = subprocess.Popen([str(executable), *arguments], stdin=subprocess.PIPE,
                                       stdout=out, stderr=err, env=env, cwd=workspace)
            processes.append(process)
            return process, output
        try:
            host, host_output = start("host", ["--headless", "--mock", "--store", str(root / "store"),
                "--config", str(config), "--children", "1", "--prompt", "initial"])
            wait_for(socket.exists, [host])
            assert (root / "store").is_dir() and not (root / "unused").exists()
            watch, watch_output = start("watch", ["--watch", *mode])
            initial = wait_for(lambda: completed(watch_output, "initial"), [host, watch])
            controller, controller_output = start("controller", ["--attach", str(socket), *mode])
            wait_for(lambda: completed(controller_output, "initial"), [host, controller])
            prompt = "explicit second turn"
            if structured:
                # A second typed controller cannot silently become a watcher.
                busy = subprocess.run([str(executable), "--attach", str(socket), "--attach-json"],
                                      stdin=subprocess.DEVNULL, capture_output=True, env=env, timeout=5)
                assert busy.returncode != 0 and b"denied" in busy.stderr, busy
                assert b"replacement" not in busy.stdout
                bad_records = [
                    b"/shutdown", b"{}", b'{"type":"shutdown"}',
                    b'{"type":"cancel","text":"extra"}',
                    b'{"type":"submit","text":"bad\\u0000byte"}',
                    b'{"type":"submit","text":"a","text":"b"}',
                    b'{"type":"continue","text":"test","node":"18446744073709551616"}',
                ]
                for serial, data in enumerate(bad_records, 1):
                    controller.stdin.write(data + b"\n")
                    controller.stdin.flush()
                    result = wait_for(lambda: receipt(controller_output, serial), [host, controller])
                    assert result["result"] == -1, result
                watch.stdin.write(b'{"type":"cancel"}\n')
                watch.stdin.flush()
                assert wait_for(lambda: receipt(watch_output, 1), [host, watch])["result"] == -16
                prompt = '/shutdown\nsecond line with "quotes", Ω and a literal backslash \\'
                data = json.dumps({"type": "submit", "text": prompt}).encode()
            else:
                data = prompt.encode()
            controller.stdin.write(data + b"\n")
            controller.stdin.flush()
            second = wait_for(lambda: completed(watch_output, prompt), [host, watch, controller])
            wait_for(lambda: completed(controller_output, prompt), [host, controller])
            assert initial["session"] == second["session"] and initial["generation"] == second["generation"]
            assert int(second["sequence"]) > int(initial["sequence"])
            assert len(second["items"]) == 4
            if structured:
                result = wait_for(lambda: receipt(controller_output, len(bad_records) + 1), [host, controller])
                assert result["result"] == 0
                assert second["mediaCapabilities"] & 4
                png = bytes.fromhex("89504e470d0a1a0a0000000d4948445200000001000000010802000000907753"
                                    "de0000000c49444154789c636060f80f00010301000889c2ec0000000049454e44ae426082")
                token = "c" * 32
                begin = {"type":"media-begin", "upload":token, "mime":"image/png", "bytes":len(png)}
                watch.stdin.write(json.dumps(begin).encode() + b"\n")
                watch.stdin.flush()
                assert wait_for(lambda: receipt(watch_output, 2), [host, watch])["result"] == -16
                serial = len(bad_records) + 1
                def media_command(body, expected=0):
                    nonlocal serial
                    serial += 1
                    controller.stdin.write(json.dumps(body).encode() + b"\n")
                    controller.stdin.flush()
                    result = wait_for(lambda: receipt(controller_output, serial), [host, controller])
                    assert result["result"] == expected, (body["type"], result)
                media_command(begin)
                media_command({"type":"media-chunk", "upload":token, "offset":1, "hex":"00"}, -1)
                media_command({"type":"media-chunk", "upload":token, "offset":0, "hex":png[:5].hex()})
                media_command({"type":"media-chunk", "upload":token, "offset":5, "hex":png[5:].hex()})
                media_command({"type":"media-finish", "upload":token})
                media_command({"type":"submit-parts", "parts":[{"text":"Compare this"}, {"upload":token}], "output":"image"})
                wait_for(lambda: len(list((root / "store").rglob("media.*"))) == 2, [host, controller])
                wait_for(lambda: any(len(v["items"]) >= 6 and v["items"][-1][1:3] == [2, 0]
                                     for v in replacements(watch_output)), [host, watch, controller])
                view = replacements(watch_output)[-1]
                assert view["mediaRead"] is True and "hex" not in view
                user, assistant = view["items"][-2][0], view["items"][-1][0]
                def read(process, path, sequence, node, index, offset, limit, expected=0):
                    body = {"type":"media-read", "node":node, "part":index, "offset":offset, "limit":limit}
                    process.stdin.write(json.dumps(body).encode() + b"\n")
                    process.stdin.flush()
                    got = wait_for(lambda: receipt(path, sequence), [host, process])
                    assert got["result"] == expected, (body, got)
                    pages = [json.loads(line) for line in path.read_text().splitlines()
                             if line.startswith('{"type":"media-part"')]
                    if expected:
                        assert not any(p["input"] == str(sequence) for p in pages)
                        return
                    return next(p for p in pages if p["input"] == str(sequence))
                first = read(watch, watch_output, 3, user, 0, 0, 8192)
                assert first["count"] == 2 and first["kind"] == "text" and bytes.fromhex(first["hex"]) == b"Compare this"
                descriptor = read(watch, watch_output, 4, user, 1, 0, 0)
                assert descriptor["mime"] == "image/png" and descriptor["bytes"] == len(png) and descriptor["hex"] == ""
                page = read(controller, controller_output, serial + 1, user, 1, 4, len(png))
                assert page["asset"] == descriptor["asset"] and bytes.fromhex(page["hex"]) == png[4:]
                page = read(watch, watch_output, 5, assistant, 0, 0, 8)
                assert page["count"] == 1 and bytes.fromhex(page["hex"]) == png[:8]
                read(watch, watch_output, 6, user, 1, len(png) + 1, 4, -1)
                read(watch, watch_output, 7, user, 0, 0, 8193, -1)
                read(watch, watch_output, 8, "9999999", 0, 0, 0, -4)
                controller.stdin.close()
            else:
                controller.stdin.write(b"/quit\n")
                controller.stdin.flush()
            assert controller.wait(timeout=6) == 0
            watch.send_signal(signal.SIGTERM)
            assert watch.wait(timeout=6) == (1 if structured else 0)
            host.send_signal(signal.SIGTERM)
            assert host.wait(timeout=6) == 0
            assert host_output.read_bytes() == b"", "headless host wrote conversation directly"
            print("headless local root/watch/controller: PASS")
        except BaseException:
            for path in sorted([*root.glob("*.err"), *root.glob("*.out")]):
                print(path.name + ": " + path.read_text(), file=sys.stderr)
            raise
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                process.wait()
                if process.stdin:
                    process.stdin.close()
            for stream in streams:
                stream.close()


if __name__ == "__main__":
    main()
