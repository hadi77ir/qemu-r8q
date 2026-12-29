import json, subprocess, sys, tempfile
from pathlib import Path
HERE = Path(__file__).parent
def run(log_text, scn):
    with tempfile.TemporaryDirectory() as d:
        log = Path(d)/"g.log"; log.write_text(log_text)
        s = Path(d)/"s.json"; s.write_text(json.dumps(scn))
        r = subprocess.run([sys.executable, str(HERE/"hw-sim.py"), "replay",
                            "--log", str(log), "--json", str(s)],
                           capture_output=True, text=True)
        return r.returncode, json.loads(r.stdout)
def test_pass_absent_fail():
    scn = {"feature":"x","steps":[
        {"name":"a","do":"expect_log","pattern":"boot_completed"},
        {"name":"b","do":"expect_absent","pattern_ok":"ims registered",
         "pattern_absent":"SIM absent"},
        {"name":"c","do":"expect_log","pattern":"never"}]}
    rc, rows = run("t=1 boot_completed=1\nSIM absent\n", scn)
    assert [r["verdict"] for r in rows] == ["PASS","ABSENT","FAIL"] and rc == 1
def test_crashloop():
    scn = {"feature":"x","steps":[{"name":"c","do":"expect_no_crashloop",
           "pattern":"ril.*exited","max":2}]}
    rc, rows = run("ril exited\n"*5, scn)
    assert rows[0]["verdict"] == "FAIL"
def test_inject_touch_live_and_replay():
    import socket, threading
    scn = {"feature":"touch","steps":[
        {"name":"tap","do":"inject_touch","action":"tap","x":540,"y":1200},
        {"name":"swipe","do":"inject_touch","action":"swipe",
         "x":540,"y":1800,"x2":540,"y2":600,"steps":8},
        {"name":"up","do":"inject_touch","action":"up"}]}
    rc, rows = run("", scn)  # replay: injection skipped
    assert [r["verdict"] for r in rows] == ["SKIP"]*3 and rc == 0
    with tempfile.TemporaryDirectory() as d:
        log = Path(d)/"g.log"; log.write_text("")
        s = Path(d)/"s.json"; s.write_text(json.dumps(scn))
        sock_path = str(Path(d)/"tsp.sock")
        srv = socket.socket(socket.AF_UNIX)
        srv.bind(sock_path); srv.listen(1)
        got = []
        def serve():
            conn, _ = srv.accept()
            data = b""
            while len(got) < 3:
                chunk = conn.recv(4096)
                if not chunk:
                    break
                data += chunk
                while b"\n" in data:
                    line, data = data.split(b"\n", 1)
                    got.append(line.decode())
            conn.close()
        t = threading.Thread(target=serve, daemon=True); t.start()
        r = subprocess.run([sys.executable, str(HERE/"hw-sim.py"), "live",
                            "--log", str(log), "--tsp", sock_path,
                            "--json", str(s)],
                           capture_output=True, text=True, timeout=30)
        t.join(timeout=5); srv.close()
        rows = json.loads(r.stdout)
        assert [x["verdict"] for x in rows] == ["PASS"]*3, rows
        assert got == ["tap 540 1200",
                       "swipe 540 1800 540 600 8", "up"], got
