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
