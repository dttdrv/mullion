# contract: run.py starts a test only where the free memory holds its peak beside what the tests running may still grow
# by. an unmeasured test runs alone. a measured test must fit even alone. a run records each test's peak
# (finish, admitted). the free memory and the footprints are stubbed, the tests are real processes, and each says when
# it started and ended, so the overlaps are what ran at once.
import importlib.util
import json
import os
import sys
import tempfile
import threading
from pathlib import Path
from unittest.mock import patch

FREE = 8 << 30
# a test is sampled after a second, so each runs longer than that
TEST = "import time; print(time.time(), flush=True); time.sleep(1.5); print(time.time())"


def main():
    spec = importlib.util.spec_from_file_location('run', sys.argv[1])
    run = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(run)
    failures = []
    # footprint(1) also prints a group summary that discounts shared pages.
    first = 'python3.11 [1465]: 64-bit    Footprint: 8831408 B (16384 bytes per page)\n'
    other = 'cat [1470]: 64-bit    Footprint: 1392904 B (16384 bytes per page)\n'
    for pids, output, want in [('1465', first, 8831408),
                               ('1465 1470', first + other + 'Summary Footprint: 10126008 B\n', 10224312)]:
        with patch.object(run.subprocess, 'run', side_effect=[
                run.subprocess.CompletedProcess([], 0, stdout=text) for text in (pids, output)]):
            held = run.footprint(1465)
        if held != want:
            failures.append(f'processes {pids}: counted {held} bytes, expected {want}')
    run.available = lambda: FREE
    run.pressure = lambda: 1
    run.footprint = lambda group: 0
    with tempfile.TemporaryDirectory() as temporary:
        run.PEAKS = Path(temporary, 'peaks.json')

        def together(case, peaks, want):
            """runs one test of each peak (None: never measured) at once; whether each pair overlapped as `want` says"""
            run.PEAKS.write_text(json.dumps({f"{Path(sys.executable).name} -c {i}": peak
                                             for i, peak in enumerate(peaks) if peak is not None}))
            logs = [Path(temporary, f"{case}.{i}") for i in range(len(peaks))]
            threads = [threading.Thread(target=run.finish, args=([sys.executable, '-c', f"{TEST} #{i}"], {}, 30, log))
                       for i, log in enumerate(logs)]
            # the key names the program and its arguments: the test's text, here told apart by a comment
            run.measured = lambda command, env: f"{Path(command[0]).name} -c {command[2].rsplit('#', 1)[1]}"
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            spans = [list(map(float, log.read_text().split())) for log in logs]
            for (a, b), overlap in want.items():
                got = spans[a][0] < spans[b][1] and spans[b][0] < spans[a][1]
                if got != overlap:
                    failures.append(f"{case}: tests {a} and {b} {'ran' if got else 'did not run'} at once")
            return json.loads(run.PEAKS.read_text())

        together('fits', [FREE // 3, FREE // 3], {(0, 1): True})
        together('too much', [FREE // 3 * 2, FREE // 3 * 2], {(0, 1): False})
        together('never measured', [None, 1], {(0, 1): False})
        together('fits exactly', [FREE], {})
        log = Path(temporary, 'too large')
        started = Path(temporary, 'started')
        command = [sys.executable, '-c', f"from pathlib import Path; Path({str(started)!r}).touch(); {TEST} #0"]
        run.PEAKS.write_text(json.dumps({run.measured(command, {}): FREE + 1}))
        verdict, detail, _ = run.run(command, {}, 30, log)
        if (started.exists() or verdict != 'failed' or 'not started' not in detail or
                str(FREE + 1) not in detail or str(FREE) not in detail):
            failures.append(f"too large alone: {verdict} {detail}")
        try:
            run.finish(command, {}, 30, log)
        except SystemExit as error:
            if started.exists() or "not started" not in str(error):
                failures.append(f"unexpected refusal: {error}")
        else:
            failures.append("a caller reading the exit status could report a crash for a test that never ran")
        run.available = lambda: FREE + 1
        if run.finish(command, {}, 30, log)[0] or not started.exists() or len(log.read_text().split()) != 2:
            failures.append("did not run after memory became available")
        run.available = lambda: FREE
        held_by = FREE // 4
        run.footprint = lambda group: held_by
        recorded = together('recorded', [None], {})
        if recorded.get(f"{Path(sys.executable).name} -c 0") != held_by:
            failures.append(f"recorded: peak {recorded} after a test held {held_by}")
    for failure in failures:
        print(f"wrong: {failure}")
    print(f"{'failed' if failures else 'passed'}: {len(failures)} wrong results")
    return 1 if failures else 0


if __name__ == '__main__':
    # these children only sleep. a direct run through Meson can inherit the machine's GPU lock.
    os.environ.pop('MULLION_TEST_LOCK', None)
    sys.exit(main())
