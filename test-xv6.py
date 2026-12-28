#!/usr/bin/env python3

#
# python script that tests xv6 without having to boot it and type to its shell
#
# ./test-xv6.py usertests  (runs usertests)
# ./test-xv6.py -q usertests (runs the quick tests of usertests)
# ./test-xv6.py crash  (runs the crash tests)
# ./test-xv6.py log (runs the log crash test)
# ./test-xv6.py swap (runs swap regression tests)
# ./test-xv6.py swapbench --repeats 5 --csv docs/swap-results.csv (all three policies)

import argparse
import csv
import inspect
import os
from pathlib import Path
import re
import signal
import statistics
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
from subprocess import run

sys.stdout.reconfigure(line_buffering=True)

parser = argparse.ArgumentParser()
parser.add_argument('testrex', help="test name or regular expression")
parser.add_argument("-q", action='store_true', help="usertests quick")
parser.add_argument("--csv", help="write raw swap benchmark results to this file")
parser.add_argument("--summary", help="write mean and spread per benchmark configuration")
parser.add_argument("--repeats", type=int, default=1, help="benchmark runs per configuration")
parser.add_argument("--stress-runs", type=int, default=10,
                    help="concurrent swap tests per CPU configuration")
args = parser.parse_args()
if args.repeats < 1 or args.stress_runs < 1:
    parser.error("repetition counts must be positive")

class QEMU:
    fs_image = None
    make_images = []

    def __init__(self, reset=False, cpus=None):
        if reset:
            self.build_xv6()
            self.reset_fs()
        q = ["make", *self.make_images]
        if cpus is not None:
            q.append(f"CPUS={cpus}")
        q.append("qemu")
        self.proc = subprocess.Popen(q, stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE,
                                      stderr=subprocess.STDOUT,
                                      start_new_session=True)
        os.set_blocking(self.proc.stdout.fileno(), False)
        self.output = ""
        self.outbytes = bytearray()
        self.reported = 0
        self.monitor(r"^\$ ", timeout=45)

    def reset_fs(self):
        self.fs_image.unlink(missing_ok=True)
        run(["make", *self.make_images, str(self.fs_image)], check=True)

    def build_xv6(self):
        run(["make", "kernel/kernel"], check=True)

    def save_output(self):
        try:
            Path("test-xv6.out").write_text(self.output)
        except OSError as error:
            print("Could not save QEMU output:", error)

    def clear_output(self):
        self.outbytes.clear()
        self.output = ""
        self.reported = 0

    def cmd(self, c):
        if isinstance(c, str):
            c = c.encode('utf-8')
        self.proc.stdin.write(c)
        self.proc.stdin.flush()
        
    def crash(self):
        ps = run(['ps', '-opid', '--no-headers', '--ppid', str(self.proc.pid)], stdout=subprocess.PIPE, encoding='utf8')
        kids = [int(line) for line in ps.stdout.splitlines()]
        if len(kids) == 0:
            print("no qemu")
            sys.exit(1)
        print("kill", kids[0])
        os.kill(kids[0], signal.SIGKILL)

    def stop(self):
        if self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
            except ProcessLookupError:
                pass
            self.proc.wait(timeout=5)

    def read(self):
        while True:
            try:
                buf = os.read(self.proc.stdout.fileno(), 4096)
            except BlockingIOError:
                break
            if len(buf) == 0:  # qemu exited
                break
            self.outbytes.extend(buf)
        self.output = self.outbytes.decode("utf-8", "replace")

    def lines(self):
        return self.output.splitlines()

    def error(self, *regexps):
        print("FAIL: match failed", regexps)
        for line in self.lines()[-12:]:
            print(line)
        self.save_output()
        self.stop()
        sys.exit(1)

    def match(self, *regexps, exit=True):
        found = False
        for line in self.lines():
            if any(re.match(r, line) for r in regexps):
                print(line)
                found = True
        if not found and exit:
            self.error(*regexps)
        return found

    # Print the lines matching regexp that have arrived since the last
    # call.  A trailing partial line is left for the next call, so that
    # each line is printed once, after all of it has been read.
    def progress(self, regexp):
        end = self.output.rfind("\n") + 1
        if end <= self.reported:
            return
        for line in self.output[self.reported:end].splitlines():
            if re.match(regexp, line):
                print(line)
        self.reported = end

    def monitor(self, *regexps, progress="", reject=None, timeout):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.read()
            if progress:
                self.progress(progress)
            if re.search(r"panic:|SOME TESTS FAILED" +
                         ("|" + reject if reject else ""), self.output):
                self.error(*regexps)
            if self.match(*regexps, exit=False):
                return
            if self.proc.poll() is not None:
                break
            time.sleep(0.1)
        self.error(*regexps)

def crash_log(delay):
    q = QEMU(True)
    try:
        q.cmd("logstress f0 f1 f2 f3 f4 f5\n")
        q.monitor(r"^logstress: writing$", timeout=30)
        time.sleep(delay)
        q.crash()
    finally:
        q.stop()

def recover_log():
    q = QEMU()
    ok = q.match('^recovering', exit=False)
    if ok:
        q.cmd("ls\n")
        q.monitor('f5', timeout=30)
    q.stop()
    return ok

def forphan():
    q = QEMU(True)
    q.cmd("forphan\n")
    q.monitor('wait', timeout=30)
    q.crash()
    q.stop()

def dorphan():
    q = QEMU(True)
    q.cmd("dorphan\n")
    q.monitor('wait', timeout=30)
    q.crash()
    q.stop()

def recover_orphan():
    q = QEMU()
    q.monitor('^ireclaim', timeout=30)
    q.stop()

def test_log():
    print("Test recovery of log")
    # Exercise different points during the write workload. A fixed delay
    # can miss every commit if QEMU finishes the workload before the crash.
    for i in range(20):
        crash_log(0.01 + 0.013 * i)
        if recover_log():
            print("OK")
            return
        print("log attempt ", i+1)
    print("FAIL")
    sys.exit(1)
    
def test_forphan():
    print("Test recovery of an orphaned file")
    forphan()
    recover_orphan()
    print("OK")

def test_dorphan():
    print("Test recovery of an orphaned file")
    dorphan()
    recover_orphan()
    print("OK")

def test_crash():
    test_log()
    test_forphan()
    test_dorphan()

def test_usertests(test=""):
    # execout exhausts RAM and swap repeatedly in the full suite.
    timeout = 1200
    opt = ""
    if args.q:
        opt = " -q"
        timeout = 300
    elif test != "":
        opt += " " + test
    q = QEMU(True)
    q.cmd("usertests" + opt + "\n")
    q.monitor('^ALL TESTS PASSED', progress='test', timeout=timeout)
    q.stop()

def guest_case(q, command, expectation, timeout=120):
    q.clear_output()
    q.cmd(command + "\n")
    q.monitor(expectation, progress=r"^\[(?:PASS|FAIL)\]",
              reject=r"\[FAIL\]|swapbench: FAIL:", timeout=timeout)
    match = next(line for line in q.lines() if re.match(expectation, line))
    q.monitor(r"^\$ $", timeout=30)
    return match


def run_swap_command(command, expectation, timeout=120):
    q = QEMU(True)
    try:
        return guest_case(q, command, expectation, timeout=timeout)
    finally:
        q.stop()


def test_swap():
    for command in ("api", "basic", "reuse", "pipe", "pressure"):
        run_swap_command("my_test " + command, r"^ALL MY_TESTS PASSED$")
    run_swap_command("x2ram", r"^x2ram: PASS - 80 MiB verified with no swap-out$")
    for frames, faults in ((3, 9), (4, 10)):
        run_swap_command(f"swapbench belady {frames}",
                         rf"^BELADY frames={frames} .* faults={faults}$")
    measure_swap("fifo", "scan")
    measure_swap("clock", "locality")
    measure_swap("lru", "locality")


def measure_swap(policy, workload):
    expectation = rf"^SWAPBENCH {policy} {workload} 256(?: [0-9]+){{5}} [0-9A-F]{{16}}$"
    # Approximate LRU scans the resident list on every eviction.
    timeout = 600 if policy == "lru" else 180
    line = run_swap_command(f"swapbench {policy} {workload}", expectation, timeout=timeout)
    _, _, _, mib, refs, faults, swap_in, swap_out, used, checksum = line.split()
    return {
        "policy": policy, "workload": workload, "mib": int(mib),
        "references": int(refs), "faults": int(faults), "swap_in": int(swap_in),
        "swap_out": int(swap_out), "slots_in_use": int(used),
        "checksum": checksum, "fault_rate_percent": f"{100 * int(faults) / int(refs):.4f}",
    }


def write_csv(path, rows):
    with open(path, "w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=rows[0], lineterminator="\n")
        writer.writeheader()
        writer.writerows(rows)


def summarize_swap(rows):
    summary = []
    for workload in ("scan", "locality"):
        for policy in ("fifo", "clock", "lru"):
            group = [row for row in rows if row["policy"] == policy and row["workload"] == workload]
            rates = [100 * int(row["faults"]) / int(row["references"]) for row in group]
            row = {
                "policy": policy, "workload": workload, "runs": len(group),
                "mean_fault_rate_percent": f"{statistics.mean(rates):.4f}",
                "stdev_percentage_points": f"{statistics.stdev(rates) if len(rates) > 1 else 0:.4f}",
                "min_fault_rate_percent": f"{min(rates):.4f}",
                "max_fault_rate_percent": f"{max(rates):.4f}",
            }
            for counter in ("faults", "swap_in", "swap_out"):
                values = [int(sample[counter]) for sample in group]
                row[f"mean_{counter}"] = f"{statistics.mean(values):.4f}"
                row[f"stdev_{counter}"] = f"{statistics.stdev(values) if len(values) > 1 else 0:.4f}"
            summary.append(row)
    return summary


def test_swapbench():
    rows = [dict(measure_swap(policy, workload), run=sample)
            for sample in range(1, args.repeats + 1)
            for workload in ("scan", "locality") for policy in ("fifo", "clock", "lru")]
    if len({row["checksum"] for row in rows}) != 1:
        sys.exit("FAIL: the benchmark checksums differ")
    if args.csv:
        write_csv(args.csv, rows)
    if args.summary:
        write_csv(args.summary, summarize_swap(rows))


def count_free_inodes(image):
    # The on-disk superblock and dinode layout are defined in kernel/fs.h.
    block_size = 1024
    inode_size = 64
    with image.open("rb") as disk:
        disk.seek(block_size)
        magic, _, _, inodes, _, _, inode_start, _ = struct.unpack("<8I", disk.read(32))
        if magic != 0x10203040:
            raise ValueError("invalid xv6 filesystem image")
        disk.seek(inode_start * block_size)
        entries = disk.read(inodes * inode_size)
    return sum(struct.unpack_from("<H", entries, number * inode_size)[0] == 0
               for number in range(1, inodes))


def resource_snapshot(q):
    guest_case(q, "sync", r"^\$ $")
    line = guest_case(q, "my_test resources", r"^RESOURCES free_pages=\d+ used_slots=\d+$")
    pages, slots = (int(arg.split("=")[1]) for arg in line.split()[1:])
    return pages, slots, count_free_inodes(q.fs_image)


def test_stress():
    for cpus in (1, 4):
        q = QEMU(True, cpus=cpus)
        try:
            before = resource_snapshot(q)
            for sample in range(1, args.stress_runs + 1):
                guest_case(q, "my_test concurrent", r"^ALL MY_TESTS PASSED$", timeout=180)
                print(f"PASS concurrent swap CPUS={cpus} run={sample}")
            after = resource_snapshot(q)
            for name, start, end in zip(("free_pages", "used_slots", "free_inodes"), before, after):
                print(f"CPUS={cpus} {name} before={start} after={end}")
            # Evicting a live page exchanges a RAM frame for a swap slot.
            # Compare the combined count to allow for a different residency.
            if after[0] < before[0] or after[0] - after[1] != before[0] - before[1]:
                q.error("FAIL: free pages or swap slots leaked")
            if after[2] != before[2]:
                q.error("FAIL: free inodes leaked")
            print(f"PASS resource counts CPUS={cpus}")
        finally:
            q.stop()


def grind_progress(output):
    markers = "".join(re.findall(r"^[AB]+", output, re.M))
    return markers.count("A"), markers.count("B")


def test_grind():
    for cpus in (1, 4):
        q = QEMU(True, cpus=cpus)
        try:
            q.clear_output()
            q.cmd("grind\n")
            errors = r"grind:|panic:|^\$ $"
            q.monitor(r"^[AB]{4,}", reject=errors, timeout=120)
            before = grind_progress(q.output)
            deadline = time.monotonic() + 40
            while time.monotonic() < deadline:
                time.sleep(0.25)
                q.read()
                if q.proc.poll() is not None or re.search(errors, q.output, re.M):
                    q.error("stock grind continued without errors")
            after = grind_progress(q.output)
            progress = [end - start for start, end in zip(before, after)]
            if min(progress) < 2:
                q.error("both stock grind workers made progress")
            print(f"PASS stock grind CPUS={cpus} A={progress[0]} B={progress[1]}")
        finally:
            q.stop()


def test_project():
    test_swap()
    test_stress()
    test_grind()
    test_usertests()


def run_tests():
    print(args)
    exact = globals().get("test_" + args.testrex)
    if inspect.isfunction(exact):
        exact()
        return
    rex = args.testrex
    tests = [test for name, test in inspect.getmembers(sys.modules[__name__])
             if name.startswith("test_") and inspect.isfunction(test) and re.search(rex, name)]
    if tests:
        for test in tests:
            test()
    else:
        test_usertests(test=args.testrex)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="xv6-test-", dir="/tmp") as temp:
        QEMU.fs_image = Path(temp) / "fs.img"
        QEMU.make_images = [f"FS_IMAGE={QEMU.fs_image}", f"SWAP_IMAGE={temp}/swap.img"]
        run_tests()
