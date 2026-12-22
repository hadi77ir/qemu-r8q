#!/usr/bin/env python3
"""Check a qemu-r8q commit message is Linux style.

Usage: check-commit-msg.py <file>   (commit-msg hook shape)
       check-commit-msg.py --range <rev-range>

Rules (Augustus): subsystem(module): imperative summary <=75 chars,
no stage prefix, no trailing period; blank line; body
wrapped ~75; Signed-off-by trailer present.  Pushed history
is not rewritten; this gates new commits only.
"""
import re
import subprocess
import sys

SUBJECT = re.compile(r"^[\w./-]+\([\w./-]+\): \S")
STAGE = re.compile(r"^\d+\(r8q\):")


def check(msg):
    lines = [l.rstrip() for l in msg.splitlines()
             if not l.startswith("#")]
    while lines and not lines[-1]:
        lines.pop()
    errors = []
    if not lines:
        return ["empty message"]
    subject = lines[0]
    if len(subject) > 75:
        errors.append(f"subject {len(subject)} chars > 75")
    if subject.endswith("."):
        errors.append("subject ends with a period")
    if STAGE.match(subject):
        errors.append("stage prefix in subject; stage goes in body")
    if not SUBJECT.match(subject):
        errors.append("subject must be 'subsystem(module): summary'")
    if len(lines) > 1 and lines[1]:
        errors.append("second line must be blank")
    for line in lines[2:]:
        if len(line) > 78 and not line.startswith(("Fixes:",
                                                    "Signed-off-by:")):
            errors.append(f"body line {len(line)} chars > 78: {line[:40]}")
            break
    if not any(l.startswith("Signed-off-by: ") for l in lines):
        errors.append("missing Signed-off-by trailer")
    return errors


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--range":
        out = subprocess.check_output(
            ["git", "log", "--format=%H", sys.argv[2]], text=True)
        bad = 0
        for rev in out.split():
            msg = subprocess.check_output(
                ["git", "show", "-s", "--format=%B", rev], text=True)
            errors = check(msg)
            if errors:
                bad += 1
                print(rev[:12], "; ".join(errors))
        return 1 if bad else 0
    with open(sys.argv[1]) as f:
        errors = check(f.read())
    for e in errors:
        print("commit-msg:", e, file=sys.stderr)
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
