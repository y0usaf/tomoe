#!/usr/bin/env python3
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

TOMOE = sys.argv[1]
CLIENT = sys.argv[2]
RUNTIME = os.environ["XDG_RUNTIME_DIR"]
SOCKET_NAME = "dual-e2e"
JSON_PATH = os.path.join(RUNTIME, f"tomoe.{SOCKET_NAME}.sock")


def fail(message):
    raise RuntimeError(f"e2e-dual-seat: FAIL {message}")


def rpc(method, params=None, timeout=5.0):
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    sock.connect(JSON_PATH)
    request = {"id": 1, "method": method}
    if params is not None:
        request["params"] = params
    sock.sendall(json.dumps(request).encode() + b"\n")
    file = sock.makefile("rb")
    try:
        while True:
            line = file.readline()
            if not line:
                fail(f"{method}: connection closed without reply")
            frame = json.loads(line)
            if frame.get("id") != 1:
                continue
            if "error" in frame:
                raise RuntimeError(frame["error"])
            return frame.get("result")
    finally:
        file.close()
        sock.close()


class Session:
    def __init__(self, name):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(5.0)
        self.sock.connect(JSON_PATH)
        self.file = self.sock.makefile("rb")
        self.next_id = 0
        reply = self.call("agent_session", {"session": name})
        self.name = reply["session"]

    def call(self, method, params=None):
        self.next_id += 1
        request = {"id": self.next_id, "method": method}
        if params is not None:
            request["params"] = params
        self.sock.sendall(json.dumps(request).encode() + b"\n")
        while True:
            line = self.file.readline()
            if not line:
                raise RuntimeError(f"{method}: connection closed")
            frame = json.loads(line)
            if frame.get("id") != self.next_id:
                continue
            if "error" in frame:
                raise RuntimeError(frame["error"])
            return frame.get("result")

    def close(self):
        try:
            self.file.close()
        finally:
            self.sock.close()


def read(path):
    try:
        with open(path, "r", encoding="utf-8", errors="replace") as file:
            return file.read()
    except FileNotFoundError:
        return ""


def wait_for(predicate, what, timeout=8.0):
    deadline = time.time() + timeout
    while time.time() < deadline:
        value = predicate()
        if value:
            return value
        time.sleep(0.02)
    fail(f"timed out waiting for {what}")


def log_count(path, needle):
    return sum(1 for line in read(path).splitlines() if line == needle or line.startswith(needle))


def main():
    work = tempfile.mkdtemp(prefix="e2e-dual-seat.", dir=RUNTIME)
    log_tomoe = os.path.join(work, "tomoe.log")
    log_a = os.path.join(work, "a.log")
    log_b = os.path.join(work, "b.log")
    tomoe_out = open(log_tomoe, "wb")
    a_out = open(log_a, "wb")
    b_out = open(log_b, "wb")
    env = os.environ.copy()
    env["WAYLAND_DISPLAY"] = SOCKET_NAME
    procs = []

    def cleanup():
        for proc in procs:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        if os.path.exists(JSON_PATH) and not getattr(cleanup, "quitted", False):
            try:
                rpc("quit", timeout=1)
            except Exception:
                pass
        for stream in (tomoe_out, a_out, b_out):
            try:
                stream.close()
            except Exception:
                pass

    def dump():
        for name, path in (("tomoe", log_tomoe), ("A", log_a), ("B", log_b)):
            sys.stderr.write(f"--- {name} ---\n{read(path)}\n")

    try:
        tomoe = subprocess.Popen(
            [TOMOE, "--socket", SOCKET_NAME, "--backend", "headless", "--no-watch",
             "--test-gfx-software"],
            stdout=tomoe_out, stderr=subprocess.STDOUT, env=env)
        procs.append(tomoe)
        deadline = time.time() + 10.0
        ready = False
        while time.time() < deadline:
            if tomoe.poll() is not None:
                dump()
                fail(f"tomoe exited {tomoe.returncode}")
            result = subprocess.run([TOMOE, "--socket", SOCKET_NAME, "inspect"],
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if result.returncode == 0:
                ready = True
                break
            time.sleep(0.05)
        if not ready:
            dump()
            fail("tomoe did not become ready")

        client_a = subprocess.Popen([CLIENT, "A"], stdout=a_out, stderr=subprocess.STDOUT, env=env)
        client_b = subprocess.Popen([CLIENT, "B"], stdout=b_out, stderr=subprocess.STDOUT, env=env)
        procs.extend([client_a, client_b])
        wait_for(lambda: "ready A" in read(log_a) and "ready B" in read(log_b),
            "both Wayland clients ready")

        def windows():
            return rpc("windows")

        def window_by_app(app_id):
            for entry in windows():
                if entry.get("app_id") == app_id:
                    return entry
            return None

        wait_for(lambda: window_by_app("dual-A") and window_by_app("dual-B"),
            "both windows mapped")
        rec_a = wait_for(lambda: window_by_app("dual-A") if window_by_app("dual-A") and
            window_by_app("dual-A").get("geometry") else None, "window A geometry")
        rec_b = wait_for(lambda: window_by_app("dual-B") if window_by_app("dual-B") and
            window_by_app("dual-B").get("geometry") else None, "window B geometry")
        id_a = rec_a["id"]
        id_b = rec_b["id"]

        rpc("command", {"name": "focus-window", "arguments": {"window": str(id_a)}})
        def a_keyboard_focused():
            focused = [entry for entry in windows() if entry.get("focused")]
            if len(focused) != 1 or focused[0]["id"] != id_a:
                return None
            lines = [line for line in read(log_a).splitlines()
                     if line.startswith("event A seat0 keyboard ") and
                     (" enter" in line or " leave" in line)]
            return True if lines and lines[-1].endswith("keyboard enter") else None
        wait_for(a_keyboard_focused, "window A seat0 keyboard focus stable")

        view_before = rpc("view")
        rec_a = window_by_app("dual-A")
        geom_a = rec_a["geometry"]
        cx = int(geom_a["x"] + geom_a["w"] / 2)
        cy = int(geom_a["y"] + geom_a["h"] / 2)
        pointer_result = subprocess.run(
            [CLIENT, "--pointer", str(cx), str(cy), "1280", "720"],
            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env, text=True)
        if pointer_result.returncode != 0:
            fail(f"virtual pointer failed: {pointer_result.stderr}")
        def a_pointer_focused():
            lines = [line for line in read(log_a).splitlines()
                     if line.startswith("event A seat0 pointer ") and
                     (" enter" in line or " leave" in line)]
            return True if lines and lines[-1].startswith("event A seat0 pointer enter") else None
        wait_for(a_pointer_focused, "window A seat0 pointer focus stable")
        base_a = read(log_a)

        try:
            rpc("agent_focus", {"window": id_b})
            fail("unbound agent_focus was accepted")
        except RuntimeError as error:
            if "agent_session required" not in str(error):
                fail(f"unexpected unbound agent_focus error: {error}")

        session = Session("dual-e2e")
        session.call("agent_focus", {"window": id_b, "x": 40, "y": 50})
        wait_for(lambda: "event B seat-ai keyboard enter" in read(log_b) and
            "event B seat-ai pointer enter" in read(log_b),
            "window B seat-ai focus")

        session.call("agent_key", {"window": id_b, "key": "a"})
        wait_for(lambda: log_count(log_b, "event B seat-ai keyboard key") >= 2,
            "window B seat-ai key events")

        text_before = log_count(log_b, "event B seat-ai keyboard key")
        session.call("agent_text", {"window": id_b, "text": "hi"})
        wait_for(lambda: log_count(log_b, "event B seat-ai keyboard key") >= text_before + 4,
            "window B seat-ai text events")

        session.call("agent_click", {"window": id_b, "x": 60, "y": 70, "button": "left"})
        wait_for(lambda: "event B seat-ai pointer button 272 1" in read(log_b) and
            "event B seat-ai pointer button 272 0" in read(log_b) and
            "event B seat-ai pointer motion 60 70" in read(log_b),
            "window B seat-ai pointer events")

        status = rpc("agent_status")
        if status.get("window") != id_b or status.get("session") != "dual-e2e":
            fail(f"agent_status did not report window B: {status}")
        if not status.get("keyboard") or not status.get("pointer"):
            fail(f"agent_status missing seat-ai focus: {status}")

        focused = [entry for entry in windows() if entry.get("focused")]
        if len(focused) != 1 or focused[0]["id"] != id_a:
            fail(f"seat0 focus changed from A {id_a}: {focused}")
        if rpc("view") != view_before:
            fail("seat0 view changed while seat-ai worked")

        rpc("lease", {"window": id_a, "supervised": True})
        keys_a = log_count(log_a, "event A seat0 keyboard key")
        rpc("act", {"window": id_a, "action": "key", "key": "x"})
        wait_for(lambda: log_count(log_a, "event A seat0 keyboard key") >= keys_a + 2,
            "window A seat0 key events during seat-ai activity")
        rpc("unlease", {"window": id_a})
        log_a_text = read(log_a)[len(base_a):]
        if "event A seat0 keyboard leave" in log_a_text or "event A seat0 pointer leave" in log_a_text:
            fail("window A received a seat0 leave while seat-ai was active")
        print(f"e2e-dual-seat: seat-ai A isolation PASS (B window {id_b}, A window {id_a})")

        session.close()
        wait_for(lambda: "event B seat-ai keyboard leave" in read(log_b) and
            "event B seat-ai pointer leave" in read(log_b),
            "window B seat-ai leave on teardown")
        def cleared():
            value = rpc("agent_status")
            return value if value.get("window") == 0 and value.get("session") == "" and \
                not value.get("keyboard") and not value.get("pointer") else None
        status = wait_for(cleared, "seat-ai teardown to clear focus")
        log_a_text = read(log_a)[len(base_a):]
        if "event A seat0 keyboard leave" in log_a_text or "event A seat0 pointer leave" in log_a_text:
            fail("window A received a seat0 leave on seat-ai teardown")
        focused = [entry for entry in windows() if entry.get("focused")]
        if len(focused) != 1 or focused[0]["id"] != id_a:
            fail(f"seat0 focus changed on seat-ai teardown: {focused}")
        print("e2e-dual-seat: seat-ai teardown zero residue PASS")

        for client in (client_a, client_b):
            client.terminate()
            client.wait(timeout=3)
        procs.remove(client_a)
        procs.remove(client_b)
        rpc("quit")
        cleanup.quitted = True
        code = tomoe.wait(timeout=5)
        procs.remove(tomoe)
        if code != 0:
            dump()
            fail(f"tomoe exited {code}")
        for path in (os.path.join(RUNTIME, SOCKET_NAME), JSON_PATH):
            if os.path.exists(path):
                fail(f"leftover socket {path}")
        print("e2e-dual-seat: PASS")
        return 0
    except Exception as error:
        dump()
        sys.stderr.write(f"{error}\n")
        return 1
    finally:
        cleanup()


if __name__ == "__main__":
    sys.exit(main())
