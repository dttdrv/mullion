#!/usr/bin/env python3
"""runs the build's tests in a Wine, once as each GPU family, and prints what each made of them.

the tests are the build's own (meson's intro-tests.json: what tests/*/meson.build declares), run in a Wine the
build's libraries are installed into. the bridge answers as the GPU it runs on, so the families are the GPU's own
('native') and 'native-metal3', which keeps Direct3D 12 off Metal 4 (MULLION_D3D12_METAL4=0), as on macOS 15. a test passes when it says so on
every repeat: one that fails, ends without a result, outlives its time or answers differently on one repeat has failed.
the run fails on a missing result, a failure or skip that tests/known.txt does not have, or a listed test that
passes. a pass or skip is kept under the hash of what the test depends on (CACHE), and a test whose hash has one
is not run again (--fresh runs it all the same).
"""
import argparse
import atexit
import concurrent.futures
import contextlib
import faulthandler
import fcntl
import functools
import hashlib
import json
import os
import re
import runpy
import select
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

# what a test's last word and exit status make of it (tests/*/..._test.hpp)
RESULTS = {"passed": 0, "skipped": 77}


# Python runs signal handlers on the main thread. it can be joining the very worker that needs to stop waiting.
class Termination:
    def __init__(self):
        self.listen()
        os.register_at_fork(after_in_child=self.after_fork)

    def after_fork(self):
        # macOS closed the queue. drop its Python owner before the descriptor can be reused.
        del self.signals
        self.listen()

    def listen(self):
        self.ended = False
        self.waiting = None
        self.signals = select.kqueue()
        self.signals.control([select.kevent(signal.SIGTERM, filter=select.KQ_FILTER_SIGNAL, flags=select.KQ_EV_ADD)], 0)

    def end(self, *_):
        self.ended = True
        # raising out of join can end the interpreter before the worker removes its waiting marker
        if self.waiting is None:
            sys.exit("ended")

    def wait(self, seconds):
        if not self.ended and self.signals.control(None, 1, seconds):
            self.ended = True
        return self.ended

    def is_set(self):
        return self.ended


ENDING = Termination()
signal.signal(signal.SIGTERM, ENDING.end)
# `kill -USR1 <pid>` writes where each of the runner's threads is to its output, which a runner that stops moving is
# read by: no debugger is attached to a process here (12-05: a conformance run sat 23 minutes on a test that had ended)
faulthandler.register(signal.SIGUSR1, all_threads=True)
# how long a test waits for a machine short of memory before the run gives up
PATIENCE = 1800
# how long the machine's lock is left free for a job that waits for it
TURN = 6
# how long a run keeps the machine's lock from test to test while another job waits for it: a handover costs the
# waiter's look (5 s) and the TURN, which per test was most of a short test's time
SLICE = 120
# how long a test may say nothing after a fault of the GPU's before it counts as hung
QUIET = 30
# what says where a hung test's threads are, set by environment(): the Wine's binary and the build's program for it
# (tests/d3d11/where.cpp), the build's modules by name, and the symbolizer of the build's toolchain
WHERE = {}
# the Objective-C runtime keeps freed objects as zombies under the tests and says when one is messaged (Foundation,
# NSDebug.h: NSZombieEnabled): an object released once too often names itself there, whatever its memory holds by then
ZOMBIES = {"NSZombieEnabled": "YES"}
# the options that do the work mullion.conf leaves out by default (docs/CODE.md 2.5)
COMPLETE = ";".join(
    f"{option}=True"
    for option in (
        "d3d12.emulateDepthBounds",
        "d3d12.timestampQueries",
        "d3d11.timestampQueries",
        "d3d12.immediateMarkers",
        "d3d12.reportEmulatedFeatures",
    )
)
# every failure and skip that is known, by what the test said, with its cause: one that is not there, or that says
# something else, is new, whatever the test is called
KNOWN = Path(__file__).with_name("known.txt")
# under Metal's validation (--validate) a test can also answer otherwise, so those runs have their own
KNOWN_VALIDATED = Path(__file__).with_name("known-validated.txt")


def libraries(builds):
    """the libraries a Wine takes from the builds, the first build that has one giving it: unix ones, then PE ones"""
    unix, pe = {}, {}
    for build in builds:
        for path in sorted(build.glob("src/*/unix/[!.]*.so")):
            unix.setdefault(path.name, path)
        for path in sorted(build.glob("src/*/[!.]*.dll")):
            pe.setdefault(path.name, path)
    return unix, pe


# Wine's names for a PE file's machine (IMAGE_FILE_HEADER.Machine)
MACHINES = {0x8664: "x86_64", 0xAA64: "aarch64", 0x14C: "i386"}


def pe_machine(pe):
    with open(pe, "rb") as file:
        file.seek(0x3C)
        file.seek(int.from_bytes(file.read(4), "little"))
        header = file.read(6)
        if len(header) == 6 and header[:4] == b"PE\0\0":
            return int.from_bytes(header[4:], "little")


def machine(pe):
    return MACHINES.get(pe_machine(pe))


def builtin(pe):
    """whether the build marked the library as one of Wine's own (winebuild --builtin), which Wine loads from beside
    its own; a library without the mark is an application's, loaded from the prefix"""
    with open(pe, "rb") as file:
        file.seek(0x40)
        return file.read(16) == b"Wine builtin DLL"


# the directories a Wine keeps its Direct3D-on-Metal libraries in apart from lib/wine, and loads them from in place of
# those: MetalSharp's lib/mullion and CrossOver's lib/dxmt. a build installed only into lib/wine runs there unseen
RUNTIMES = ("mullion", "dxmt")


def install_files(files):
    # stage all the directories before replacing a library. a PE DLL and its Unix half can live on different volumes.
    batches = {}
    for target, source in files.items():
        batches.setdefault(target.parent, {})[source] = target
    stages, moves = set(), []
    try:
        for folder, batch in batches.items():
            stage = Path(tempfile.mkdtemp(dir=folder))
            stages.add(stage)
            subprocess.run(["/bin/cp", "-cp" if sys.platform == "darwin" else "-p", *batch, stage], check=True)
            for source, target in batch.items():
                previous = None
                if os.path.lexists(target):
                    previous = stage / ("." + target.name)
                    try:
                        os.link(target, previous, follow_symlinks=False)
                    except OSError:
                        # some volumes do not support hard links
                        shutil.copy2(target, previous, follow_symlinks=False)
                moves.append((stage / source.name, target, previous))
        try:
            for new, target, _ in moves:
                new.replace(target)
        except BaseException:
            for new, target, previous in reversed(moves):
                # a signal can arrive after rename, before Python records success
                if os.path.lexists(new):
                    continue
                try:
                    if previous is None:
                        target.unlink()
                    else:
                        previous.replace(target)
                except OSError as error:
                    stages.discard(new.parent)
                    print(f"could not restore {target}: {error}. Kept {new.parent}", file=sys.stderr)
            raise
    finally:
        for stage in stages:
            shutil.rmtree(stage)


def install(wine, prefix, unix, dlls):
    runtimes = [wine / "lib" / name for name in RUNTIMES if (wine / "lib" / name).is_dir()]
    copies = {}
    lib = wine / "lib" / "wine"
    native = prefix_machine(prefix)
    folders = {kind: system(prefix, kind) for kind in set(dlls.values())}
    for kind, folder in folders.items():
        if (native and kind not in (native, "i386")) or not folder.is_dir():
            sys.exit(f"{prefix} has no system directory for {kind} libraries")
    for path, kind in dlls.items():
        directory = lib / f"{kind}-windows"
        copies[folders[kind] / path.name] = path
        if builtin(path):
            copies[directory / path.name] = path
            for runtime in runtimes:
                target = runtime / directory.name / path.name
                if target.exists():
                    copies[target] = path
        if path.stem + ".so" in unix:
            # a WoW64 Wine runs a 32-bit library's unix side as the host's, from the one unix directory it has
            own = lib / f"{kind}-unix"
            if not own.is_dir() and kind == "i386":
                hosts = [p for p in lib.glob("*-unix") if p.is_dir()]
                if len(hosts) == 1:
                    own = hosts[0]
            if not own.is_dir():
                sys.exit(f"cannot locate a unique Unix runtime for {path.name} ({kind}) in {lib}")
            library = unix[path.stem + ".so"]
            copies[own / library.name] = library
            for runtime in runtimes:
                theirs = runtime / own.name / library.name
                if theirs.is_file():
                    copies[theirs] = library
    install_files(copies)


def clone(wine, to):
    """a copy of a Wine's installation to install builds into, made again when the Wine changes. macOS lets an arm64
    Wine run Windows programs only with the 4KB-page entitlement, which a Wine one builds and signs ad hoc cannot have,
    and honours that entitlement only in the app bundle whose provisioning profile grants it: the copy is of the whole
    outermost bundle the Wine is in (or of the Wine alone outside one), its binaries kept as they are, with their
    signatures and entitlements, so a Wine of another product runs the tests without the runner changing it. cp sets
    directory modes after filling them, even for read-only bundles. -c shares unchanged files on APFS and copies
    them on filesystems without cloning. only the copy needs to be writable for the install"""
    source = wine.resolve()
    bundle = next((parent for parent in reversed(source.parents) if parent.suffix == ".app"), None)
    root = bundle or source
    copy = to / root.name if bundle else to
    stamp = to / ".mullion-clone"
    key = f"{source}\n{(source / 'bin' / 'wine').resolve().stat().st_mtime_ns}\n"
    if not (stamp.exists() and stamp.read_text() == key):
        if to.exists():
            subprocess.run(["chmod", "-R", "u+w", str(to)], check=True)
            shutil.rmtree(to)
        to.mkdir(parents=True)
        # the root's contents: outside a bundle the copy is the directory just made, which cp would put it in
        subprocess.run(["/bin/cp", "-cRp", f"{root}/.", str(copy)], check=True)
        subprocess.run(["chmod", "-R", "u+w", str(copy)], check=True)
        stamp.write_text(key)
    return copy / source.relative_to(bundle) if bundle else copy


# what the library and Metal say when the GPU's work went wrong under a test: a command buffer that failed
# (src/d3d12/d3d12_command_queue.cpp, src/mullion/mullion_command_queue.cpp), a rule of Metal's validation broken
# (Metal's debug layer), a shader's access that Metal's shader validation refused, which it reports and fills with zeros
# while the command buffer still completes (VALIDATION), a message to an Objective-C object that was freed (ZOMBIES)
FAULTS = ("Device error", "failed assertion", "Invalid Metal usage", "message sent to deallocated instance",
          "MTLResourceUsage flags mismatch or missing")
# Metal's API and shader validation, with the shader's reports on stderr, in the test's log (metalvalidation(1))
VALIDATION = {"MTL_DEBUG_LAYER": "1", "MTL_SHADER_VALIDATION": "1", "MTL_SHADER_VALIDATION_REPORT_TO_STDERR": "1"}
# --validate-shaders: shader validation alone, a fraction of the API validation's cost, for the tests of one shader
# path; MULLION_SHADER_LOG puts what the GPU logs in the test's log as well (src/winemetal/unix/winemetal_unix.c)
SHADER_VALIDATION = {"MTL_SHADER_VALIDATION": "1", "MTL_SHADER_VALIDATION_REPORT_TO_STDERR": "1", "MULLION_SHADER_LOG": "1"}


def waiting(markers):
    """whether a live process has a marker in the directory; a dead one's is removed"""
    for marker in Path(markers).glob("*"):
        try:
            os.kill(int(marker.name), 0)
            return True
        except (ProcessLookupError, ValueError):
            marker.unlink(missing_ok=True)
    return False


def first(asking):
    """whether no live waiter asked before this run did: the lock goes in the order asked, as lock.sh takes it"""
    # made again if taken away, at the back; opening it keeps an existing one's time
    asking.open("a").close()
    mine = asking.stat().st_mtime_ns, int(asking.name)
    for marker in asking.parent.glob("*"):
        try:
            if (marker.stat().st_mtime_ns, int(marker.name)) < mine:
                os.kill(int(marker.name), 0)
                return False
        except PermissionError:
            return False
        except (ProcessLookupError, ValueError, FileNotFoundError):
            pass
    return True


# the tests of this run that hold the machine's lock (--jobs), and whether and since when this run has it: kept from
# test to test for a SLICE while another job waits, and for as long as none does
HOLDERS = threading.Condition()
HOLDERS.count, HOLDERS.kept, HOLDERS.since = 0, False, 0.0


def due(lock, urgent):
    """whether this run lets the lock go: another job waits, and this run has had its SLICE or the other is urgent"""
    return not urgent and waiting(lock + ".waiting") and (
        time.monotonic() - HOLDERS.since >= SLICE or waiting(lock + ".urgent"))


def owned(lock):
    """whether this process holds the lock: what it keeps may have been taken away, as a dead owner's is"""
    try:
        return Path(lock, "pid").read_text() == str(os.getpid())
    except (FileNotFoundError, NotADirectoryError):
        return False


def let_go(lock):
    """leaves the lock, under HOLDERS with no test of this run holding it"""
    with open(lock + ".guard", "a") as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        if HOLDERS.kept:
            shutil.rmtree(lock, ignore_errors=True)
            HOLDERS.kept = False
    # the others look for the lock every few seconds: a waiter gets that long to take it, and takes its mark away once
    # it has
    for _ in range(TURN * 10):
        if not waiting(lock + ".waiting"):
            break
        time.sleep(0.1)


@contextlib.contextmanager
def alone():
    """one GPU job at a time on a machine that has others: MULLION_TEST_LOCK names their lock, a directory that holds
    its owner's process id and is taken over when the owner is gone. held for this run's tests, and let go between
    two of them once another job waits for it and this run has had it for a SLICE"""
    lock = os.environ.get("MULLION_TEST_LOCK")
    # MULLION_TEST_URGENT marks a run that others let go first, for as long as it lives: a check of one change
    # waits for one test of a long run, not for its turns
    urgent = lock and os.environ.get("MULLION_TEST_URGENT")
    if ENDING.is_set():
        sys.exit("ended")
    with HOLDERS:
        # a waiter, which says so in the lock's .waiting directory, gets the lock once the tests that hold it end
        while lock and HOLDERS.count and due(lock, urgent):
            if ENDING.is_set():
                sys.exit("ended")
            HOLDERS.wait(1)
        if lock and not HOLDERS.count and HOLDERS.kept and not owned(lock):
            HOLDERS.kept = False
        if lock and not HOLDERS.count and HOLDERS.kept and due(lock, urgent):
            let_go(lock)
        if urgent and not hasattr(alone, "marker"):
            alone.marker = Path(lock + ".urgent", str(os.getpid()))
            alone.marker.parent.mkdir(exist_ok=True)
            alone.marker.touch()
            atexit.register(alone.marker.unlink, missing_ok=True)
        if lock and not HOLDERS.kept:
            asking = Path(lock + ".waiting", str(os.getpid()))
            asking.parent.mkdir(exist_ok=True)
            try:
                ENDING.waiting = asking
                if ENDING.is_set():
                    sys.exit("ended")
                asking.touch()
                while True:
                    # the guard is never removed: publication and takeover must lock the same inode, including shell users
                    with open(lock + ".guard", "a") as guard:
                        fcntl.flock(guard, fcntl.LOCK_EX)
                        if urgent or (not waiting(lock + ".urgent") and first(asking)):
                            try:
                                os.mkdir(lock)
                                Path(lock, "pid").write_text(str(os.getpid()))
                                break
                            except FileExistsError:
                                try:
                                    os.kill(int(Path(lock, "pid").read_text()), 0)
                                except (ProcessLookupError, FileNotFoundError, ValueError):
                                    shutil.rmtree(lock, ignore_errors=True)
                    # a look every 5 s, and at once when the run is told to end
                    if ENDING.wait(5):
                        sys.exit("ended")
            finally:
                asking.unlink(missing_ok=True)
                ENDING.waiting = None
            HOLDERS.kept, HOLDERS.since = True, time.monotonic()
            # a lock kept past the last test goes with the run, however it ends but killed
            if not hasattr(alone, "leaving"):
                alone.leaving = atexit.register(lambda: HOLDERS.kept and owned(lock) and let_go(lock))
            if ENDING.is_set():
                sys.exit("ended")
        HOLDERS.count += 1
    try:
        yield
    finally:
        with HOLDERS:
            HOLDERS.count -= 1
            if lock and not HOLDERS.count and (ENDING.is_set() or due(lock, urgent)):
                let_go(lock)
            HOLDERS.notify_all()


def pressure():
    """the kernel's memory pressure level: 1 when normal"""
    return int(subprocess.run(["sysctl", "-n", "kern.memorystatus_vm_pressure_level"], capture_output=True, text=True).stdout)


def footprint(group):
    """the memory a test's processes hold, as the kernel counts it against them (footprint(1))"""
    pids = subprocess.run(["pgrep", "-g", str(group)], capture_output=True, text=True).stdout.split()
    said = subprocess.run(["footprint", "-f", "bytes", "--noCategories", *(f"--pid={pid}" for pid in pids)],
                          capture_output=True, text=True).stdout if pids else ""
    # footprint(1) prints the same pages again under Summary for multiple processes.
    return sum(map(int, re.findall(r"(?<!Summary )Footprint: (\d+) B", said)))


# the process groups of the tests running now, of which the one that holds the most memory ends when the machine runs
# short of it, and the lock that picks that one
RUNNING = set()
PRESSED = threading.Lock()
# the most memory each test took when it last ran on this machine, by what it runs as (measured)
PEAKS = Path.home() / "Library" / "Caches" / "Mullion" / "test-peaks.json"
# the tests running now and the memory each may take, None for one never measured; `lone` counts the tests never
# measured that wait to run alone, before which no other starts
ADMITTED = threading.Condition()
ADMITTED.reserved, ADMITTED.lone = {}, 0


def available():
    """the memory the kernel counts free (memory_pressure(1) gives its percentage) above the share at which it leaves
    the normal pressure level"""
    level, threshold, total = map(int, subprocess.run(
        ["sysctl", "-n", "kern.memorystatus_level", "kern.vm_pressure_level_transition_threshold", "hw.memsize"],
        capture_output=True, text=True).stdout.split())
    return total * (level - threshold) // 100


def measured(command, env, *, selector=None):
    """keep a test's worst case across GPU families and Metal versions, separating validation and any exact
    conformance selector. a program and argument basenames alone can run many different cases."""
    parts = [Path(part).name for part in command]
    if selector is not None:
        parts.append(selector)
    if "MTL_DEBUG_LAYER" in env:
        parts.append("validated")
    return " ".join(parts)


def peaks():
    try:
        return json.loads(PEAKS.read_text())
    except (FileNotFoundError, json.JSONDecodeError):
        return {}


class NotStarted(SystemExit):
    """a caller that expects a process exit status must stop before interpreting the log"""


def admitted(peak):
    """whether a test that took `peak` may start beside the tests running: the free memory holds it and what those may
    still grow by to their own peaks, with the machine at the normal pressure level after. a test never measured starts
    alone, and nothing starts beside it or before it"""
    reserved = ADMITTED.reserved
    if peak is None:
        return not reserved
    if ADMITTED.lone or None in reserved.values():
        return False
    if not reserved:
        if peak and peak > (free := available()):
            raise NotStarted(f"not started, measured peak {peak} bytes, {free} bytes available")
        return True
    return available() >= peak + sum(max(0, taken - footprint(group)) for group, taken in reserved.items())


def finish(command, env, seconds, log, cwd=None, *, peak_key=None, selector=None):
    """return exit status (None on timeout) and seconds from launch, excluding admission and diagnostics. a GPU test on
    a machine short of memory can take the machine down with it, and so can tests that grow together after they
    started: a test starts only where the free memory holds the most it took when it last ran here (PEAKS) beside
    what the tests running may still grow by, and one never measured runs alone. nothing starts at a pressure level
    above normal (the kernel's, 1 when normal), and the test waits for that up to PATIENCE seconds, not while it has
    the machine's lock; once the machine is short of memory all the same, the running test that holds the most ends,
    and fails with that said"""
    if peak_key is not None and selector is not None:
        raise ValueError("specify either a custom peak key or a conformance selector")
    key = peak_key if peak_key is not None else measured(command, env, selector=selector)
    peak = peaks().get(key)
    with ADMITTED:
        ADMITTED.lone += peak is None
    pressed = 0
    while True:
        with alone():
            with ADMITTED:
                calm = pressure() == 1
                start = calm and admitted(peak)
                if start:
                    ADMITTED.lone -= peak is None
                    out = open(log, "wb")
                    # Wine can trace between two writes of a single printf, even inside the test's verdict.
                    trace = tempfile.TemporaryFile(dir=log.parent)
                    started = time.monotonic()
                    # the test runs on this lock: one that runs tests itself must not wait for it
                    process = subprocess.Popen(
                        command, env={k: v for k, v in env.items() if k != "MULLION_TEST_LOCK"}, cwd=cwd, stdin=subprocess.DEVNULL,
                        stdout=out, stderr=trace, start_new_session=True
                    )
                    ADMITTED.reserved[process.pid] = peak
            if start:
                with out, trace:
                    RUNNING.add(process.pid)
                    taken = 0
                    # the test and what it started, which nothing else is in the session of, do not outlive their time
                    # or this runner: a test left behind would use the GPU without the lock
                    try:
                        # a test whose GPU work failed, or that called a result wrong, has failed: once it is also
                        # quiet, nothing waits for it
                        while time.monotonic() - started < seconds:
                            # a runner told to end stops its test with it: one left running would hold the GPU
                            if ENDING.is_set():
                                sys.exit("ended")
                            try:
                                return process.wait(1), time.monotonic() - started
                            except subprocess.TimeoutExpired:
                                taken = max(taken, footprint(process.pid))
                                level = pressure()
                                if level > 1:
                                    with PRESSED:
                                        if process.pid == max(set(RUNNING), key=footprint) and process.poll() is None:
                                            os.killpg(process.pid, signal.SIGKILL)
                                            with open(log, "a") as note:
                                                note.write(f"failed: ended at the kernel's memory pressure level {level}, "
                                                           "holding the most memory of the tests running\n")
                                            return process.wait(), time.monotonic() - started
                                info = os.fstat(trace.fileno())
                                if time.time() - max(log.stat().st_mtime, info.st_mtime) > QUIET:
                                    lines = log.read_text(errors="replace").splitlines()
                                    lines += os.pread(trace.fileno(), info.st_size, 0).decode(errors="replace").splitlines()
                                    if faults(lines) or any(line.startswith("wrong: ") for line in lines):
                                        break
                        elapsed = time.monotonic() - started
                        where(command, env, process, log)
                        return None, elapsed
                    finally:
                        RUNNING.discard(process.pid)
                        if process.poll() is None:
                            os.killpg(process.pid, signal.SIGKILL)
                            process.wait()
                        with ADMITTED:
                            del ADMITTED.reserved[process.pid]
                            # a new selector stays alone until sampled. a short run says nothing about its peak.
                            if taken or selector is None:
                                known = peaks()
                                known[key] = max(known.get(key, 0), taken)
                                PEAKS.parent.mkdir(parents=True, exist_ok=True)
                                PEAKS.with_suffix(f".{os.getpid()}").write_text(json.dumps(known, indent=0, sort_keys=True))
                                PEAKS.with_suffix(f".{os.getpid()}").replace(PEAKS)
                            ADMITTED.notify_all()
                        if trace.seek(0, os.SEEK_END):
                            trace.seek(0)
                            if out.seek(0, os.SEEK_END):
                                out.write(b"\n")
                            shutil.copyfileobj(trace, out)
        pressed += 10 * (not calm)
        if pressed > PATIENCE:
            with ADMITTED:
                ADMITTED.lone -= peak is None
            sys.exit(f"memory pressure level {pressure()} for {PATIENCE} s: no test started")
        with ADMITTED:
            ADMITTED.wait(10)


def compiler(builds):
    """the C compiler the build's own programs for Windows are made with"""
    for build in builds:
        path = build / "meson-info" / "intro-compilers.json"
        if path.is_file():
            return json.loads(path.read_text())["host"]["c"]["exelist"]
    raise FileNotFoundError("no Meson compiler information in " + ", ".join(map(str, builds)))


def symbolizer(builds):
    """the build's toolchain's symbolizer, or one on the PATH: a Mac that only runs the tests has no toolchain, and
    names a hung test's places by offset"""
    try:
        found = shutil.which(compiler(builds)[0])
    except FileNotFoundError:
        found = None
    local = found and shutil.which(str(Path(found).resolve().with_name("llvm-symbolizer")))
    return local or shutil.which("llvm-symbolizer")


def named(file, offset):
    """the function and line the build's symbols give an offset in a module: the function the source has there, not
    what the compiler put into it"""
    tool = WHERE["symbolizer"]()
    if not tool:
        return hex(offset)
    said = subprocess.run([tool, f"--obj={file}", "--relative-address", "-f", "-C", "-p", "-s", hex(offset)],
                          capture_output=True, text=True).stdout.strip()
    return said.splitlines()[-1].replace(" (inlined by) ", "") if said else hex(offset)


def where(command, env, process, log):
    """what a test in the Wine that outlived its time leaves behind. in its log: where every thread of its program is
    in Windows, a line a thread (tests/d3d11/where.cpp, which has until it has said nothing for as long as a hung test
    may), and under `stuck:` the innermost frame each thread has in the build's own modules with the number of
    threads there, and the threads that never gave their stack. beside its log: where the threads of its processes
    are in macOS, in the libraries' unix halves and the system's (sample, for as long as it samples when it is not
    told)"""
    if command[:1] != WHERE.get("tool", [])[:1] or len(WHERE["tool"]) < 2:
        return
    pids = subprocess.run(["pgrep", "-g", str(process.pid)], capture_output=True, text=True).stdout.split()
    samples = [subprocess.Popen(["sample", pid, "-file", f"{log}.{pid}.sample"], stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) for pid in pids]
    with open(log, "ab") as out:
        asked = time.time()
        reader = subprocess.Popen(WHERE["tool"] + [Path(command[1]).name], env=env, stdin=subprocess.DEVNULL, stdout=out,
                                  stderr=subprocess.STDOUT, start_new_session=True)
        while reader.poll() is None and time.time() - max(asked, log.stat().st_mtime) < QUIET:
            time.sleep(1)
        if reader.poll() is None:
            os.killpg(reader.pid, signal.SIGKILL)
        reader.wait()
    for sample in samples:
        sample.wait()
    files = dict(WHERE["files"], **{Path(command[1]).name.lower(): command[1]})
    places, text = {}, log.read_text(errors="replace")
    silent = set(" ".join(re.findall(r"^threads: \w+:(.*)$", text, re.M)).split()) - set(re.findall(r"^(?:where|refused): \w+ (\w+):", text, re.M))
    if silent:
        places["gave no stack (" + " ".join(sorted(silent)) + ")"] = len(silent)
    for refusal in re.findall(r"^refused: \w+ \w+: (.*)$", text, re.M):
        places[f"refused by {refusal}"] = places.get(f"refused by {refusal}", 0) + 1
    for frames in re.findall(r"^where: \w+ \w+:(.*)$", text, re.M):
        own = [(module, offset) for module, offset in (frame.rsplit("+", 1) for frame in frames.split()) if module.lower() in files]
        # a thread with no frame in what was built is where its innermost frame is
        place = f"in {own[0][0]}: {named(files[own[0][0].lower()], int(own[0][1], 16))}" if own else "in " + (frames.split() or ["no frame"])[0]
        places[place] = places.get(place, 0) + 1
    with open(log, "a") as out:
        out.write("stuck: " + "; ".join(f"{count} {place}" for place, count in places.items()) + "\n")


def faults(lines):
    return [line for line in lines if any(fault in line for fault in FAULTS)]


def run(command, env, seconds, log, cwd=None, host=False):
    """the command's verdict, and what it said last. a test of the host's own is meson's, which judges it by its exit
    status: where it says no result, that is its verdict"""
    try:
        status, elapsed = finish(command, env, seconds, log, cwd)
    except NotStarted as error:
        log.write_text(f"failed: {error}\n")
        return "failed", f"failed: {error}", 0
    lines = [line for line in log.read_text(errors="replace").splitlines() if line.strip()]
    if status is None:
        return "failed", f"still running after {elapsed:.0f} s: {lines[-1] if lines else 'nothing'}", elapsed
    # a test's result is the last line that starts with one
    said = next((line for line in reversed(lines) if line.split(":")[0] in (*RESULTS, "failed")), "")
    word = said.split(":")[0]
    if host and not said and status in RESULTS.values():
        word = next(word for word, code in RESULTS.items() if code == status)
        said = lines[-1] if lines else word
    if RESULTS.get(word) == status or (word == "failed" and status == 1):
        # a readback after a device fault may hold what an earlier pass left, even when it looks wrong
        if word != "skipped" and (errors := faults(lines)):
            # a binding error can repeat per dispatch while all pixels and the process return success
            if word == "passed" and errors[0].startswith("Invalid Metal usage: ") and len(set(errors)) == 1:
                return "failed", f"exit status 0 after: Metal validation: {errors[0]}", elapsed
            return "failed", f"said '{said}' after: {errors[0]}", elapsed
        return word, said, elapsed
    last = said or (lines[-1] if lines else "nothing")
    # an assertion in a Metal call ends at the Wine thunk. keep the diagnostic that preceded the thunk's own assertion.
    if status == 3 and not said and len(lines) >= 4 and last.startswith('Assertion failed: !status && "unix call failed"'):
        header, detail, end = lines[-4:-1]
        title = re.fullmatch(r"\w+:\d+: failed assertion `(.+)", header)
        if title and end == "'" and faults(lines) == [header]:
            last = f"Metal validation: {title[1]}: {detail}"
    return "failed", f"exit status {status} after: {last}", elapsed


def arguments(parser):
    """what says where the tests run: the builds, the Wine and its prefix"""
    parser.add_argument("--build", action="append", required=True, type=Path,
                        help="a meson build directory; with several, the first that has a library or the tests gives them")
    parser.add_argument("--wine", required=True, type=Path, help="a Wine's installation: the directory with bin/wine")
    parser.add_argument("--prefix", type=Path, help="the Wine prefix of the tests (made if missing); default: tests-prefix in the first build")
    # a flag, not an option with a value: the test names may follow it (CONTRIBUTING.md, faults.py, mutate.py)
    parser.add_argument("--validate", action="store_true", help="run under Metal's API and shader validation")
    parser.add_argument("--validate-shaders", action="store_true", help="run under Metal's shader validation alone")
    parser.add_argument("--no-install", action="store_true", help="leave the Wine's libraries as they are")
    parser.add_argument("--clone", nargs="?", const=True, type=Path,
                        help="run in a copy of the Wine, made in this directory (default: tests-wine in the first build) "
                             "and installed into, never the Wine itself: for a signed Wine of another product")
    parser.add_argument("--compilers", type=Path,
                        help="a directory with Microsoft's shader compilers (d3dcompiler_47.dll, dxcompiler.dll and "
                             "dxil.dll, in any subdirectories: tests/compilers.py makes one), put into the prefix by "
                             "their machine; default: tests-compilers in the first build, then the Wine's "
                             "share/wine/shadercompilers, for what the prefix lacks")


# Microsoft's shader compilers, which the tests compile their HLSL with (docs/TESTING.md, section 4), and what each is
FRONT_ENDS = ("dxil", "dxbc")
FAMILIES = ("native", "native-metal3")
COMPILERS = {"d3dcompiler_47.dll": "DXBC compiler (d3dcompiler_47)", "dxcompiler.dll": "DXIL compiler (dxcompiler)"}


def prefix_machine(prefix):
    """wineboot uses the native ntdll. the other system directory may be missing or left over."""
    for name in ("ntdll.dll", "kernel32.dll"):
        dll = prefix / "drive_c/windows/system32" / name
        if dll.is_file() and (code := pe_machine(dll)) is not None:
            if code in (0xA641, 0xA64E):  # ARM64EC and ARM64X share the ARM64 system directory
                return "aarch64"
            if code not in MACHINES:
                sys.exit(f"unknown architecture {code:#x} in {prefix}")
            return MACHINES[code]
    registry = prefix / "system.reg"
    if registry.is_file():
        with registry.open("rb") as file:
            for line in file:
                if line.rstrip() == b"#arch=win32":
                    return "i386"
                if line.startswith(b"["):
                    break


def system(prefix, kind):
    """the prefix's system directory of a machine's libraries: syswow64 for i386 in a 64-bit prefix"""
    windows = prefix / "drive_c" / "windows"
    if kind == "i386" and prefix_machine(prefix) != "i386":
        wow = windows / "syswow64"
        if wow.is_symlink():
            sys.exit(f"{wow} must be a directory in the prefix")
        return wow
    return windows / "system32"


@functools.cache
def arm64x_reader():
    check = Path(__file__).resolve().parents[1] / ".github" / "check-arm64x.py"
    return runpy.run_path(str(check))["is_arm64x"]


def compatible(path, arch, kind, arm):
    return arch == kind or (arm and arch == "aarch64" and kind == "x86_64" and arm64x_reader()(path))


def compilers(prefix, kind, arm):
    """the compilers the prefix has for programs of a machine: Microsoft's of that machine, never Wine's own, which
    compiles fewer of the tests' shaders"""
    def present(name):
        path = system(prefix, kind) / name
        return path.is_file() and compatible(path, machine(path), kind, arm) and not builtin(path)
    return {name for name in COMPILERS if present(name) and (name != "dxcompiler.dll" or present("dxil.dll"))}


def install_compilers(source, wine, prefix, replace, programs=()):
    """Microsoft's compilers found under source (and DXC's dxil.dll) into the prefix's system directories, each by its
    machine. arm64 and emulated x64 programs share system32. without replace only what the prefix lacks"""
    windows = prefix / "drive_c" / "windows"
    native = prefix_machine(prefix) or (
        "aarch64" if (wine / "lib" / "wine" / "aarch64-windows").is_dir() else "x86_64")
    primary = "x86_64" if native == "aarch64" and "x86_64" in programs and "aarch64" not in programs else native
    selected = {}
    for path in sorted(source.rglob("*.dll")):
        name = path.name.lower()
        if name not in (*COMPILERS, "dxil.dll"):
            continue
        arch = machine(path)
        kind = "i386" if arch == "i386" and (windows / "syswow64").is_dir() else primary
        if not compatible(path, arch, kind, native == "aarch64"):
            continue
        target = system(prefix, kind) / name
        if target not in selected or arch == native:
            selected[target] = path, kind
    copies = {}
    for target, (path, kind) in selected.items():
        if replace or not target.is_file() or not compatible(target, machine(target), kind, native == "aarch64") or builtin(target):
            copies[target] = path
    install_files(copies)


@functools.cache
def compilers_named(program):
    """the compilers a program names: imports, or loads by name"""
    data = Path(program).read_bytes().lower()
    return {name for name in COMPILERS if name.encode() in data}


def needs(test):
    """the compilers a test uses: DXC's unless it runs as dxbc, and d3dcompiler_47 unless it runs as dxil, of those its
    program names"""
    argument = test["cmd"][1] if len(test["cmd"]) > 1 else None
    return {name for name in compilers_named(test["cmd"][0])
            if not (name == "dxcompiler.dll" and argument == "dxbc") and not (name == "d3dcompiler_47.dll" and argument == "dxil")}


# the passes and skips of tests, each under the hash of what it depends on (kept)
CACHE = Path.home() / "Library" / "Caches" / "mullion-tests"


@functools.cache
def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


# what a library's name is made of
NAME = frozenset(b"abcdefghijklmnopqrstuvwxyz0123456789_.-")


@functools.cache
def held(path):
    """the libraries a file names, as imports or as names it loads by, in ASCII or UTF-16: each name read back from
    a .dll, which a search finds many times faster than a pattern over every byte"""
    data, names = Path(path).read_bytes().lower(), set()
    for coding, width in (("ascii", 1), ("utf-16-le", 2)):
        suffix = ".dll".encode(coding)
        at = data.find(suffix)
        while at >= 0:
            start = at
            while start >= width and data[start - width] in NAME and (width == 1 or data[start - 1] == 0):
                start -= width
            if start < at:
                names.add(data[start:at + len(suffix)].decode(coding))
            at = data.find(suffix, at + 1)
    return names


def loaded(program, pe, wine):
    """the build's PE libraries a program loads, and those they load, also through the Wine's own (Wine's d3d10_1.dll
    loads the build's d3d10core.dll): each that a library it reaches names"""
    paths = {path.name.lower(): path for path in pe.values()}
    lib = wine / "lib" / "wine"
    kind = machine(program)
    own = lib / ("aarch64-windows" if kind == "x86_64" and (lib / "aarch64-windows").is_dir() else f"{kind}-windows")
    found, todo = set(), [program]
    while todo:
        for name in held(todo.pop()) - found:
            path = paths.get(name) or (own / name if (own / name).is_file() else None)
            if path:
                found.add(name)
                todo.append(path)
    return found & paths.keys()


# what the environment names for a test to write into, which its result does not depend on
OUTPUTS = ("MULLION_TEST_LOCK", "MULLION_TEST_URGENT", "MULLION_DIAG_PATH", "MULLION_LOG_PATH", "MULLION_TEST_SHADERS")


def identity(path):
    """a file's digest, or a directory's files by name, size and time"""
    if path.is_file():
        return digest(path)
    return [(str(file.relative_to(path)), file.stat().st_size, file.stat().st_mtime_ns)
            for file in sorted(path.rglob("*")) if file.is_file()]


def kept(test, env, pe, unix, prefix, wine, outside, emulator=None):
    """where a test's result is kept: the hash of its program, its arguments and settings with the files and
    directories they name, the build's libraries it loads with their unix sides, the compilers it uses, and what is
    outside the build (outside). None for a test that names a path that is not there: what it reads is not known"""
    program = Path(test["cmd"][0])
    paths = {path.name.lower(): path for path in pe.values()}
    libraries = [(name, digest(paths[name]), unix.get(paths[name].stem + ".so") and digest(unix[paths[name].stem + ".so"]))
                 for name in sorted(loaded(program, pe, wine))]
    said = sorted((k, v) for k, v in env.items() if k.startswith(("MULLION_", "DXMT_", "MTL_", "WINEDLLOVERRIDES", "NSZombie"))
                  and k not in OUTPUTS)
    named = [k for k, _ in said]
    for value in [*test["cmd"], *(v for _, v in said)]:
        # a Windows path in the Wine's Z: drive is the host's
        path = Path(re.sub(r"^[zZ]:", "", value).replace("\\", "/")) if re.match(r"^([zZ]:\\|/)", value) else None
        if path and not path.exists():
            return None
        named.append(identity(path) if path else value)
    compilers = needs(test)
    if "dxcompiler.dll" in compilers:
        compilers.add("dxil.dll")
    directory = system(prefix, machine(program))
    parts = [outside, named, libraries, [(name, digest(directory / name)) for name in sorted(compilers)]]
    if emulator:
        parts.append((emulator.name, digest(emulator)))
    return CACHE / (hashlib.sha256(json.dumps(parts).encode()).hexdigest() + ".json")


def wine_root(binary):
    # bin/wine can point inside wine.app. the libraries belong to the installation we invoked.
    return binary.parent.parent


def outside(binary, repeat, installed):
    """what a test's result depends on outside the build: this runner, the Wine (each file's size and time) but for
    the build's libraries installed in it, which a test's key holds as it loads them, the configuration file the
    libraries read from the directory the tests run in, the macOS and the GPU, and how many times each test runs"""
    wine = wine_root(binary)
    files = [(str(path.relative_to(wine)), path.stat().st_size, path.stat().st_mtime_ns)
             for path in sorted((wine / "lib" / "wine").rglob("*")) if path.is_file() and path.name not in installed]
    configuration = [(name, digest(name)) for name in ("mullion.conf", "dxmt.conf") if Path(name).is_file()]
    macos = subprocess.run(["sw_vers", "-buildVersion"], capture_output=True, text=True).stdout.strip()
    chip = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()
    return [digest(__file__), digest(binary), files, configuration, macos, chip, repeat]


class Unusable(Exception):
    """a Wine that cannot run Windows programs here"""


def killed(process, binary):
    """a Wine's setup command that failed, said plainly when macOS ended it"""
    if process.returncode in (-signal.SIGKILL, 128 + signal.SIGKILL):
        raise Unusable(f"macOS ended {binary} (SIGKILL): an arm64 Wine needs the 4KB-page entitlement, which only a "
                       "Wine signed with it in its own app bundle has. an x86_64 Wine (Rosetta) needs none, and "
                       "--clone runs in a copy of a signed Wine, bundle and all (docs/TESTING.md, section 3)")
    process.check_returncode()


def machines(binary, env, programs):
    """the architectures a Wine runs, each with its emulator from the 64-bit registry or None for native code"""
    if binary is None:
        return {}
    lib = wine_root(binary) / "lib" / "wine"
    own = {path.name.split("-")[0]: None for path in lib.glob("*-windows")}
    if "aarch64" not in own:
        return own
    system32 = system(Path(env["WINEPREFIX"]), "aarch64")
    for kind, key, fallback in (("x86_64", "amd64", "xtajit64.dll"), ("i386", "x86", "xtajit.dll")):
        if kind not in programs or kind == "i386" and kind not in own:
            continue
        with alone():
            query = subprocess.run([binary, "reg", "query", rf"HKLM\Software\Microsoft\Wow64\{key}", "/ve", "/reg:64"],
                                   env=env, stdin=subprocess.DEVNULL, capture_output=True, timeout=30)
        if query.returncode not in (0, 1):
            killed(query, binary)
        value = re.search(rb"\bREG_SZ\s+([^\r\n]+)", query.stdout)
        module = os.fsdecode(value[1].strip()) if value else fallback
        own.pop(kind, None)
        for directory in (system32, lib / "aarch64-windows"):
            if (directory / module).is_file():
                own[kind] = directory / module
                break
    return own


def cloned(args):
    """the Wine the tests run in: --clone's copy of --wine, once made (clone)"""
    if getattr(args, "clone", None):
        to = args.clone if isinstance(args.clone, Path) else args.build[0] / "tests-wine"
        args.wine, args.clone = clone(args.wine, to.resolve()), None
    return args.wine


def release_turn():
    # the next stage can wait for this Wine while its new owner waits for our GPU turn.
    lock = os.environ.get("MULLION_TEST_LOCK")
    with HOLDERS:
        if hasattr(alone, "marker"):
            alone.marker.unlink(missing_ok=True)
            del alone.marker
        if lock and HOLDERS.kept and owned(lock):
            let_go(lock)


@contextlib.contextmanager
def session(args):
    """keep a Wine's installed libraries unchanged until its tests finish, even between GPU turns"""
    # aliases of the installation share its inode even with different temporary directories.
    with contextlib.ExitStack() as lifetime:
        lock = os.open(cloned(args), os.O_RDONLY | os.O_DIRECTORY)
        lifetime.callback(os.close, lock)
        fcntl.flock(lock, fcntl.LOCK_EX)
        lifetime.callback(release_turn)
        builds, binary, base = environment(args)
        if not getattr(args, "benchmark", False):
            if binary and (wine_root(binary) / "lib/wine/aarch64-windows").is_dir():
                # after a GPU queue wait Wine can restart wineboot under zombies, which faults after fork on macOS.
                # keep one plain client until the runner closes its stdin, even if the runner itself dies.
                with alone():
                    client = lifetime.enter_context(subprocess.Popen(
                        [binary, "cmd.exe", "/d"], env=base, stdin=subprocess.PIPE, stdout=subprocess.PIPE
                    ))
                    if not select.select([client.stdout], [], [], QUIET)[0]:
                        client.terminate()
                        raise subprocess.TimeoutExpired(client.args, QUIET)
                    if not client.stdout.read(1):
                        raise Unusable(f"{binary}: cmd ended before its prompt")
            base.update(ZOMBIES)
        yield builds, binary, base


def as_family(base, family):
    """the environment of a family as --family names one"""
    env = dict(base)
    if family.endswith("-metal3"):
        env["MULLION_D3D12_METAL4"] = "0"
    return env


def environment(args):
    """the builds, the Wine's binary and the environment of a test in it, with the builds' libraries installed"""
    builds = [build.resolve() for build in args.build]
    wine = cloned(args).resolve()
    prefix = (args.prefix or builds[0] / "tests-prefix").resolve()
    unix, pe = libraries(builds)
    base = dict(os.environ, WINEPREFIX=str(prefix), WINEDEBUG=os.environ.get("WINEDEBUG", "-all"), MULLION_SHADER_CACHE="0")
    # the tests are of the complete implementation: the work mullion.conf leaves out by default is done
    base.setdefault("MULLION_CONFIG", COMPLETE)
    base.pop("NSZombieEnabled", None)
    base.pop("MULLION_D3D12_METAL4", None)
    # the build's libraries in place of the Wine's own, Microsoft's shader compiler the prefix has (a test whose
    # compiler the prefix lacks is not run: own), and no installer or debugger that asks in a dialog
    own, native = [], []
    for path in sorted(pe.values(), key=lambda p: p.stem):
        (own if builtin(path) else native).append(path.stem)
    # a DLL built without its postprocessing target looks native and leaves the previous Wine module in use
    if native and not args.no_install:
        for build in builds:
            targets = build / "meson-info/intro-targets.json"
            if targets.exists():
                outputs = {Path(file) for t in json.loads(targets.read_text()) for file in t["filename"]}
                for path in pe.values():
                    if path.stem in native and path.with_suffix(".dll.postproc") in outputs:
                        sys.exit(f"unfinished Wine library: {path}, build {path.relative_to(build)}.postproc")
    overrides = [f"{','.join(native)}=n"] if native else []
    overrides += ["d3dcompiler_47=n,b"] + ([f"{','.join(own)}=b"] if own else []) + ["mscoree,mshtml,winedbg.exe=d"]
    base["WINEDLLOVERRIDES"] = ";".join(overrides)
    if args.validate or args.validate_shaders:
        base.update(VALIDATION if args.validate else SHADER_VALIDATION)
    binary = wine / "bin" / "wine"
    # a Wine macOS will not run runs no test of Windows: the host's own tests still run
    try:
        if not args.no_install:
            # check before wineboot: an x64 test can run on either Wine even when none of the requested DLLs fit
            lib = wine / "lib" / "wine"
            dlls = {path: machine(path) for path in pe.values()}
            for path, kind in dlls.items():
                if kind == "x86_64" and (lib / "aarch64-windows").is_dir():
                    raise Unusable(f"{path}: use the arm64 build's libraries with an arm64 Wine")
                if not kind or not (lib / f"{kind}-windows").is_dir():
                    raise Unusable(f"{path}: {wine} cannot install {kind} libraries")
        with alone():
            if not (prefix / "drive_c").exists():
                killed(subprocess.run([binary, "wineboot", "-u"], env=base, stdin=subprocess.DEVNULL), binary)
            # a display mode a test asks for is Wine's to give (win32u, sysparams.c), never the machine's display's: in
            # every prefix, as one made before the runner set this changes the real display
            killed(subprocess.run([binary, "reg", "add", r"HKCU\Software\Wine\X11 Driver", "/v", "EmulateModeset", "/d", "Y",
                                   "/f"], env=base, stdin=subprocess.DEVNULL), binary)
    except Unusable as reason:
        print(f"{reason}\n", flush=True)
        return builds, None, base
    if not args.no_install:
        install(wine, prefix, unix, dlls)
    # what --compilers names replaces the prefix's; the build's tests-compilers (tests/compilers.py), then the Wine's
    # own copies (MetalSharp's share/wine/shadercompilers), give what the prefix lacks
    chosen = getattr(args, "compilers", None)
    for source in [chosen] if chosen else [builds[0] / "tests-compilers", wine / "share" / "wine" / "shadercompilers"]:
        if source.is_dir():
            install_compilers(source, wine, prefix, replace=chosen is not None, programs=getattr(args, "programs", ()))
    WHERE.update(tool=[binary, *sorted(path for build in builds for path in build.glob("tests/*/where.exe"))][:2],
                 files={path.name.lower(): path for path in pe.values()},
                 symbolizer=functools.cache(lambda: symbolizer(builds)))
    return builds, binary, base


def explain(lines, most=6):
    """what a failed test's log says went wrong: the step it was in (tests/trace.hpp), its wrong results, what the
    library said, and Metal's own errors and validation text. at most `most` lines of a kind, each kind once"""
    kinds = {
        "in step": [line[6:] for line in lines if line.startswith("step: ")][-1:],
        "wrong": [line[7:] for line in lines if line.startswith("wrong: ")],
        "library": [line for line in lines if line.startswith(("err:", "warn:")) and not faults([line])],
        "Metal": [line for line in lines if faults([line]) or "-[MTL" in line or "AGXMetal" in line],
    }
    said = []
    for kind, found in kinds.items():
        found = list(dict.fromkeys(found))
        said += [f"{kind}: {line}" for line in found[:most]]
        if len(found) > most:
            said.append(f"{kind}: {len(found) - most} more")
    return said


def signature(said, log):
    """what a result is known by: what the test said, but for the time a hung one ran, and which results were wrong,
    so two failures of one count are two failures"""
    said = re.sub(r"^still running after \d+ s:.*", "still running", said)
    wrong = sorted({line for line in log.read_text(errors="replace").splitlines() if line.startswith("wrong: ")})
    return said + (f" [{hashlib.sha256(chr(10).join(wrong).encode()).hexdigest()[:8]}]" if wrong else "")


def wrong_result(said):
    """a test that reached a wrong result, as opposed to a compiler, setup or process failure"""
    return bool(re.match(r"failed: (?:wrong\b|(?:[1-9]\d* checks, )?[1-9]\d* "
                         r"(?:wrong\b|mismatch(?:es|ing)\b|of [1-9]\d* (?:reads|checks|pipelines)\b.* wrong\b))", said))


def known(path=None):
    """tests/known.txt: a line '<family> <test> <what it says> -- <cause>' for each failure or skip that is known. the
    GPU's own family is 'native(<its chip>)', as another chip is other evidence. only a test that ran to its verdict,
    or was skipped, can be known: one that stopped early (a check, a fault, a hang) hides every case after it"""
    path = path or KNOWN
    entries = {}
    for number, line in enumerate(path.read_text().splitlines() if path.exists() else [], 1):
        if line.strip() and not line.startswith("#"):
            fields = re.fullmatch(r"(native\(.*?\)|\S+) (\S+) (failed: \d+ wrong results \[[0-9a-f]{8}\]|skipped: .+) -- (.*\S.*)", line)
            if not fields:
                sys.exit(f"{path}:{number}: not '<family> <test> <verdict or skip> -- <cause>'")
            entries[fields[1], fields[2]] = fields[3]
    return entries


def positive(value):
    count = int(value)
    if count < 1:
        raise argparse.ArgumentTypeError("must be at least 1")
    return count


def options(parser):
    """what says which of the build's tests run, and how"""
    # Metal 4 needs macOS 26; macOS 15 runs the M1 to M4 families on Metal 3
    parser.add_argument("--family", default=",".join(FAMILIES),
                        help="'native' for the GPU's own, 'native-metal3' for Direct3D 12 without Metal 4 "
                             "(default: %(default)s)")
    parser.add_argument("--repeat", type=positive, default=1, help="how many times each test runs, giving the same answer each time")
    parser.add_argument("--fresh", action="store_true", help="run tests whose pass or skip is kept from an earlier run too")
    parser.add_argument("--jobs", type=positive, default=1,
                        help="how many tests run at once; one that fails beside others runs again alone")
    parser.add_argument("--suite", action="append", default=[], help="only tests of this suite (may repeat)")
    parser.add_argument("--exact", action="store_true", help="match whole test names instead of prefixes")
    parser.add_argument("--known", type=Path, help="the failures and skips to compare with (default: %s, %s with --validate)" % (KNOWN.name, KNOWN_VALIDATED.name))
    parser.add_argument("--record", type=Path, help="write this run's failures and skips there, in the form --known reads")
    parser.add_argument("--benchmark", action="store_true", help="run declared benchmarks instead of correctness tests")
    parser.add_argument("tests", nargs="*", help="test name prefixes, or whole names with --exact (a name without _dxil or _dxbc takes both)")


def family_error(families, allowed=FAMILIES):
    if len(set(families)) != len(families):
        return f"duplicate family in {','.join(families)}"
    if unknown := [f for f in families if f not in allowed]:
        return f"no family {','.join(unknown)}: the bridge answers as the GPU it runs on ({', '.join(FAMILIES)})"


def declared(args):
    """the first build with tests supplies the whole suite"""
    file = "intro-benchmarks.json" if getattr(args, "benchmark", False) else "intro-tests.json"
    for build in args.build:
        build = build.resolve()
        path = build / "meson-info" / file
        if path.exists() and (tests := json.loads(path.read_text())):
            args.test_build = build
            # meson runs a test in its build directory unless it names another
            for test in tests:
                test["workdir"] = test.get("workdir") or str(build)
                if test["cmd"][0].endswith(".exe"):
                    test["cmd"][0] = str(build / test["cmd"][0])
            return tests
    sys.exit("no build was set up with tests (-Denable_tests=true)")


def exact(test, name):
    # meson declares a run per front end as name_dxil or name_dxbc with that front end as its first argument
    front_end = test["cmd"][1] if len(test["cmd"]) > 1 else None
    return test["name"] == name or front_end in FRONT_ENDS and test["name"] == name + "_" + front_end


def chosen(args):
    """the build's tests the arguments name"""
    def named(t, name):
        return exact(t, name) if args.exact else t["name"].startswith(name)
    tests = [t for t in declared(args)
             if not args.suite or any(suite.split(":")[-1] in args.suite for suite in t["suite"])]
    unknown = [name for name in args.tests if not any(named(t, name) for t in tests)]
    if args.tests:
        tests = [t for t in tests if any(named(t, name) for name in args.tests)]
    if unknown:
        sys.exit("no such test: " + ", ".join(unknown))
    missing = [t["cmd"][0] for t in tests if not Path(t["cmd"][0]).exists()]
    if missing or not tests:
        sys.exit("not built: " + ", ".join(missing) if missing else "no such test")
    args.programs = {machine(program) for program in {t["cmd"][0] for t in tests if t["cmd"][0].endswith(".exe")}}
    return tests


def own(args, tests, builds, binary, base):
    """runs the build's tests as each family; how many results tests/known.txt does not hold"""
    logs = builds[0] / "meson-logs" / ("benchmarks" if getattr(args, "benchmark", False) else "tests")
    logs.mkdir(parents=True, exist_ok=True)
    # a test's flight records (WMTFlightDump) go with its logs, not where a game's go (~/Library/Logs/Mullion)
    base = dict(base)
    base.setdefault("MULLION_DIAG_PATH", str(logs))
    families = args.family.split(",")
    if error := family_error(families):
        sys.exit(error)
    results = {}
    printing = threading.Lock()
    # a test program of an architecture the Wine does not run is not run, and said so: a run without a Wine that can
    # run arm64 programs (one macOS ends, or an x86_64 Wine) still runs every test that needs none. so is one whose
    # shader compiler the prefix lacks for its architecture: a missing compiler is missing coverage (docs/TESTING.md,
    # section 4)
    runs = machines(binary, base, getattr(args, "programs", ()))
    present = {}
    not_run = {}
    for test in tests:
        if test["cmd"][0].endswith(".exe"):
            kind = machine(Path(test["cmd"][0]))
            if kind not in runs:
                not_run[test["name"]] = (f"the Wine runs no {kind} programs" if binary is not None
                                         else "no Wine runs here")
                continue
            if kind not in present:
                present[kind] = compilers(Path(base["WINEPREFIX"]), kind, "aarch64" in runs)
            missing = needs(test) - present[kind]
            if missing:
                not_run[test["name"]] = (f"the prefix has no Microsoft {' or '.join(COMPILERS[name] for name in sorted(missing))} "
                                         f"for {kind} programs (--compilers)")
    tests = [test for test in tests if test["name"] not in not_run]
    unix, pe = libraries(builds)
    # a benchmark's numbers are its result, and a test of the host's own is not of the Wine's libraries: neither is kept
    keeping = binary is not None and not getattr(args, "benchmark", False)
    beyond = outside(binary, args.repeat, set(unix) | {path.name for path in pe.values()}) if keeping else None
    wine = wine_root(binary) if binary else None
    for old in CACHE.glob("*.json") if keeping else ():
        if time.time() - old.stat().st_mtime > 30 * 24 * 3600:
            old.unlink(missing_ok=True)
    reused = []

    def one(family, test, again=False):
        key = test["name"], family
        env = as_family(base, family)
        native = not test["cmd"][0].endswith(".exe")
        command = test["cmd"] if native else [binary] + test["cmd"]
        test_env = dict(env, **test["env"])
        where = None
        if keeping and not native:
            where = kept(test, test_env, pe, unix, Path(base["WINEPREFIX"]), wine, beyond, runs[machine(command[1])])
        if where and not again and not getattr(args, "fresh", False) and where.is_file():
            verdict, said = results[key] = tuple(json.loads(where.read_text()))
            reused.append(where)
            # a result in use stays: the cache drops those no run has used for a month
            os.utime(where)
            with printing:
                print(f"{family:>6}  {verdict:7}  {test['name']:32} {'kept':>6} s  {said}", flush=True)
            return
        seconds, answers = 0.0, {}
        for attempt in range(args.repeat):
            log = logs / f"{test['name']}.{family}{'.alone' if again else ''}.{attempt}.txt"
            verdict, said, taken = run(command, test_env, test["timeout"], log, test.get("workdir") if native else None, native)
            seconds += taken
            answers[verdict, signature(said, log)] = None
        # a test gives one answer on every run: one that gives several has none
        if len(answers) > 1:
            verdict, said = "failed", "unstable: " + " / ".join(known for _, known in answers)
            answer = verdict, said
        else:
            answer = next(iter(answers))
        if again and results[key] != answer:
            answer = "failed", f"unstable: {results[key][1]} / {answer[1]}"
        results[key] = answer
        if where and answer[0] == "failed":
            where.unlink(missing_ok=True)
        elif where:
            where.parent.mkdir(parents=True, exist_ok=True)
            partial = where.with_suffix(f".{os.getpid()}.{threading.get_ident()}")
            partial.write_text(json.dumps(answer))
            partial.replace(where)
        lines = [f"{family:>6}  {verdict:7}  {test['name']:32} {seconds:6.1f} s  "
                 f"{'alone ' if again else ''}{said}"]
        if verdict == "failed":
            lines += [f"{'':17}{line}" for line in explain(log.read_text(errors="replace").splitlines()) + [f"log: {log}"]]
        with printing:
            print("\n".join(lines), flush=True)
        return verdict

    # a test of the host's own does not meet the GPU, and runs once. only Direct3D 12 reads a -metal3 family's switch
    # (as_family): a test that loads no library of it runs once of the two paths. one meson declares not parallel, as
    # one that compares the times its work takes, runs after the others, by itself
    def d3d12(test):
        return any(name.startswith("d3d12") for name in loaded(Path(test["cmd"][0]), pe, wine))
    jobs = [(family, test) for family in families for test in tests
            if (family == families[0] if not test["cmd"][0].endswith(".exe")
                else not family.endswith("-metal3") or d3d12(test) or family.removesuffix("-metal3") not in families)]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for done in concurrent.futures.as_completed([pool.submit(one, *job) for job in jobs if job[1]["is_parallel"]]):
            done.result()
    for job in jobs:
        if not job[1]["is_parallel"]:
            one(*job)
    # a shared GPU fault can fail several tests. rerunning alone helps locate it without erasing the first failure
    if args.jobs > 1:
        alone_only = []
        for family, test in jobs:
            if test["is_parallel"] and results[test["name"], family][0] == "failed":
                if one(family, test, again=True) == "passed":
                    alone_only.append(f"{family} {test['name']}")
        if alone_only:
            print("\npassed alone after failing beside others: " + ", ".join(alone_only), flush=True)

    verdicts = {key: verdict for key, (verdict, _) in results.items()}
    width = max((len(test["name"]) for test in tests), default=0)
    column = max(len(family) for family in families + ["skipped"])
    print("\n" + " " * width + "".join(f"  {family:>{column}}" for family in families))
    for test in tests:
        print(f"{test['name']:{width}}" + "".join(f"  {verdicts.get((test['name'], family), '-'):>{column}}" for family in families))
    counts = {word: sum(verdict == word for verdict in verdicts.values()) for word in ("passed", "failed", "skipped")}
    if not_run:
        reasons = sorted(set(not_run.values()))
        print(f"\n{len(not_run)} tests not run: " + "; ".join(
            f"{reason} ({', '.join(name for name, why in not_run.items() if why == reason)})" for reason in reasons), flush=True)
    print(f"\n{counts['passed']} passed, {counts['failed']} failed, {counts['skipped']} skipped; logs in {logs}")
    if reused:
        print(f"{len(reused)} of them kept from earlier runs, in {CACHE} (--fresh runs them again)")

    chip = subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], capture_output=True, text=True).stdout.strip()
    default = KNOWN_VALIDATED if getattr(args, "validate", False) or getattr(args, "validate_shaders", False) else KNOWN
    path = getattr(args, "known", None) or default
    if path != default and not path.exists():
        sys.exit(f"no such file: {path}")
    listed = known(path)
    ran = {(f"native({chip})" if family == "native" else family, name): answer
           for (name, family), answer in results.items()}
    new = [f"{family} {name} {said}" + (f" (known: {listed[family, name]})" if (family, name) in listed else "")
           for (family, name), (verdict, said) in ran.items() if verdict != "passed" and listed.get((family, name)) != said]
    fixed = [f"{family} {name}" for (family, name) in listed if ran.get((family, name), ("",))[0] == "passed"]
    print(f"{sum(verdict != 'passed' for verdict, _ in ran.values()) - len(new)} known, each with its cause in {path}")
    if getattr(args, "record", None) and not_run:
        print(f"incomplete run, did not write {args.record}")
    elif getattr(args, "record", None):
        args.record.write_text("".join(f"{family} {name} {said} -- what {builds[0].name} said\n"
                                       for (family, name), (verdict, said) in ran.items() if verdict != "passed"))
    for line in new:
        print(f"new: {line}")
    for line in fixed:
        print(f"passes, still listed as known: {line}")
    return len(not_run) + len(new) + len(fixed)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    arguments(parser)
    options(parser)
    args = parser.parse_args()
    tests = chosen(args)
    with session(args) as runtime:
        sys.exit(own(args, tests, *runtime) != 0)


if __name__ == "__main__":
    main()
