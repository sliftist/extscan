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


def space(disk):
    """What df says of the drive, in bytes."""
    command = ["df", "-B1", "--output=size,used,avail", disk["mount"]]
    if disk.get("host"):
        command = ["ssh", *SSH, disk["host"], *command]
    out = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60, text=True).stdout
    try:
        size, used, free = map(int, out.splitlines()[-1].split())
    except (IndexError, ValueError):
        raise RuntimeError(f"{' '.join(command)}: {out}") from None
    return {"size": size, "used": used, "free": free}


def update(disk):
    log = scan(disk)
    return log, space(disk)


def main():
    subprocess.run(["make", "-C", HERE], check=True)
    with open(os.path.join(DATA, "disks.json"), encoding="utf-8") as f:
        disks = json.load(f)
    space_file = os.path.join(DATA, "space.json")
    spaces = {}
    if os.path.exists(space_file):
        with open(space_file, encoding="utf-8") as f:
            spaces = json.load(f)
    failed = 0
    with ThreadPoolExecutor(max(1, len(disks))) as pool:
        for disk, job in [(d, pool.submit(update, d)) for d in disks]:
            name = f"{disk['machine']} {disk['mount']}"
            try:
                log, now = job.result()
                spaces[disk["id"]] = now
                print(f"UPDATED {name}: {now['free'] / 2 ** 30:.1f} GB free of {now['size'] / 2 ** 30:.1f} GB\n{log}\n", flush=True)
            except Exception as e:
                failed += 1
                print(f"FAILED {name}, the page keeps its old numbers\n{e}\n", flush=True)
    with open(space_file + ".part", "w", encoding="utf-8") as f:
        json.dump(spaces, f, indent=4)
    os.replace(space_file + ".part", space_file)
    sys.exit(1 if failed else 0)


main()
