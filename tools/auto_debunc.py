#!/usr/bin/env python3
"""Run debUNC with the module TCP bridge and report its real score.

Usage: python auto_debunc.py [--runs N] [--timeout S] [--script PATH]
"""
from __future__ import annotations

import argparse
import datetime
import json
from pathlib import Path
import subprocess
import re
import time

from auto_sunc import (
    LogTail,
    ROOT,
    kill_roblox,
    launch_place,
    find_player_log,
    process_alive,
    port_ready,
    send_script_bytes,
)

SCRIPT = ROOT / "Module" / ".maintenance" / "auto_tests" / "run_debunc.lua"
OUT_DIR = ROOT / "Module" / ".maintenance"
PLACE_ID = 90441122676618

READINESS = (
    b'local players = game:GetService("Players")\n'
    b'if not game:IsLoaded() then game.Loaded:Wait() end\n'
    b'local player = players.LocalPlayer\n'
    b'while not player do task.wait(); player = players.LocalPlayer end\n'
    b'task.wait(3)\n'
)


def log(msg: str) -> None:
    print(f"[{datetime.datetime.now():%H:%M:%S}] {msg}", flush=True)


def parse(output: str) -> dict:
    passed = re.findall("\U0001f7e2 (\\w[\\w.]*)", output)
    failed = re.findall("(?:\\U0001f534|\\u26d4) (\\w[\\w.]*): ([^\\n]+)", output)
    percent = re.search(r"debUNC v[\d.]+ Score for [^:]+: (\d+)%", output)
    total = re.search(r"Total tests: (\d+)", output)
    skipped = re.search(r"Skipped tests: (\d+)", output)
    missing = re.search(r"Missing functions: (\d+)", output)
    return {
        "passed_checks": len(set(passed)),
        "failed_checks": [{"name": name, "reason": reason.strip()} for name, reason in failed],
        "percent": int(percent[1]) if percent else None,
        "total": int(total[1]) if total else None,
        "skipped": int(skipped[1]) if skipped else None,
        "missing": int(missing[1]) if missing else None,
        "finished": "Missing functions:" in output,
    }


def run_once(script: Path, timeout: int, run_id: str) -> dict:
    start = time.time()
    kill_roblox()
    launch_place(PLACE_ID)
    pid = None
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        out = subprocess.run(
            ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
             "(Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Id)"],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        ).stdout.strip()
        if out.isdigit():
            pid = int(out)
            break
        time.sleep(1)
    if not pid:
        raise RuntimeError("Roblox did not start")

    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        if not process_alive(pid):
            raise RuntimeError("Roblox exited before module ready")
        if port_ready():
            break
        time.sleep(0.5)
    else:
        raise RuntimeError("module port 6969 not ready")

    send_script_bytes(READINESS + script.read_bytes())
    log("submitted debUNC runner")
    player_log = None
    tail = LogTail()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not process_alive(pid):
            raise RuntimeError("Roblox process exited")
        if player_log is None:
            player_log = find_player_log(start)
            if player_log:
                log(f"player log: {player_log}")
        if player_log:
            output = tail.read(player_log)
            report = parse(output)
            if report["finished"]:
                report.update({"status": "completed", "run_id": run_id, "place_id": PLACE_ID,
                               "player_log": str(player_log)})
                return report
        time.sleep(1)
    raise RuntimeError(f"debUNC did not finish within {timeout}s")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--script", type=Path, default=SCRIPT)
    args = ap.parse_args()
    if not args.script.is_file():
        log(f"missing test script: {args.script} - commit it or pass --script")
        return 2
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    results = []
    try:
        for index in range(1, args.runs + 1):
            run_id = datetime.datetime.now().strftime(f"auto-debunc-%Y%m%dT%H%M%SZ-r{index}")
            try:
                report = run_once(args.script, args.timeout, run_id)
                log(f"RESULT: {json.dumps(report, ensure_ascii=False)}")
            except Exception as error:
                report = {"status": "error", "run_id": run_id, "error": str(error)}
                log(f"ERROR: {error}")
            (OUT_DIR / f"{run_id}.json").write_text(
                json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            results.append(report)
    finally:
        kill_roblox()
    return 0 if results and all(r["status"] == "completed" for r in results) else 1


if __name__ == "__main__":
    raise SystemExit(main())
