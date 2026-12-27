#!/usr/bin/env python3
"""Scans every partition listed in data/disks.json, all at the same time, and updates the web page's data. See README.md."""
import json
import os
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
DATA = os.path.join(HERE, "data")
PROGRAM = os.path.join(HERE, "extscan")
SMALLEST_MB = "5"
SSH = ["-o", "BatchMode=yes", "-o", "ConnectTimeout=8"]


def run(command, stdout=None):
    done = subprocess.run(command, stdout=stdout, stderr=subprocess.PIPE, timeout=300)
    err = done.stderr.decode("utf-8", "replace").strip()
    if done.returncode:
        raise RuntimeError(f"{' '.join(command)}: exit code {done.returncode}\n{err}")
    return err


def scan(disk):
    start = time.time()
    out = os.path.join(DATA, disk["id"] + ".json")
    args = [disk["partition"], disk["mount"], SMALLEST_MB]
    host = disk.get("host")
    if not host:
        log = run([PROGRAM, *args, out], subprocess.DEVNULL)
    else:
        # Each scan has its own copy there, so two of one machine do not get in each other's way.
        there = f"/tmp/extscan-{disk['id']}-{os.getpid()}"
        run(["scp", *SSH, PROGRAM, f"{host}:{there}"], subprocess.DEVNULL)
        try:
            with open(out + ".part", "wb") as f:
                log = run(["ssh", *SSH, host, there, *args], f)
        finally:
            run(["ssh", *SSH, host, "rm", there], subprocess.DEVNULL)
        os.replace(out + ".part", out)
    return f"{log}\n{time.time() - start:.1f}s"


def main():
    subprocess.run(["make", "-C", HERE], check=True)
    with open(os.path.join(DATA, "disks.json"), encoding="utf-8") as f:
        disks = json.load(f)
    failed = 0
    with ThreadPoolExecutor(max(1, len(disks))) as pool:
        for disk, job in [(d, pool.submit(scan, d)) for d in disks]:
            try:
                print(f"UPDATED {disk['title']}\n{job.result()}\n", flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED {disk['title']}, the page keeps its old scan\n{e}\n", flush=True)
    sys.exit(1 if failed else 0)


main()
