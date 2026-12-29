# contract: run.py's GPU lock (MULLION_TEST_LOCK) is held by one live process at a time, and a run marked
# MULLION_TEST_URGENT goes first: while a live urgent run waits, no other run takes the lock even when it is free.
# an urgent run's mark lasts as long as the run, and a dead process's mark or lock is taken over.
# a run keeps the lock from one test to the next while no other run waits, and lets a waiter have it once it has
# held it for its SLICE. an attempt that does not take the lock waits before the next one; the stubbed wait tells
# the two apart, and lets a takeover make its one more attempt. a run told to end while it waits for the lock ends,
# and its waiting thread with it.
import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace


class Waited(Exception):
    pass


def main():
    spec = importlib.util.spec_from_file_location('run', sys.argv[1])
    run = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(run)

    sleeps = [0]

    def wait(seconds):
        if not sleeps[0]:
            raise Waited
        sleeps[0] -= 1

    run.ENDING.wait = wait
    dead = subprocess.Popen(['true'])
    dead.wait()
    live = os.getppid()
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        lock = str(Path(temporary, 'gpu.lock'))
        urgent = Path(lock + '.urgent')

        def attempt(case, marks, holder, marked, expected, retries=0):
            sleeps[0] = retries
            for name in ('marker', 'held'):
                if hasattr(run.alone, name):
                    delattr(run.alone, name)
            urgent.mkdir(exist_ok=True)
            for pid in marks:
                Path(urgent, str(pid)).touch()
            if holder:
                os.mkdir(lock)
                Path(lock, 'pid').write_text(str(holder))
            os.environ.pop('MULLION_TEST_URGENT', None)
            if marked:
                os.environ['MULLION_TEST_URGENT'] = '1'
            os.environ['MULLION_TEST_LOCK'] = lock
            try:
                with run.alone():
                    got = 'took' if Path(lock, 'pid').read_text() == str(os.getpid()) else 'took without owning'
            except Waited:
                got = 'waited'
            if got != expected:
                failures.append(f'{case}: {got}, want {expected}')
            for path in list(urgent.glob('*')):
                path.unlink()
            if os.path.isdir(lock):
                for path in Path(lock).glob('*'):
                    path.unlink()
                os.rmdir(lock)

        attempt('free lock, no urgent run', [], None, False, 'took')
        attempt('free lock, a live urgent run waits', [live], None, False, 'waited')
        attempt('free lock, a dead urgent run left its mark', [dead.pid], None, False, 'took')
        attempt('free lock, an urgent run among urgent ones', [live], None, True, 'took')
        attempt('held by a live run, urgent', [], live, True, 'waited')
        attempt('held by a dead run, not urgent', [], dead.pid, False, 'took', retries=1)

        # kept between tests while no one waits, then let go to a live waiter once the run has had its turn
        waiting = Path(lock + '.waiting')
        if hasattr(run.alone, 'marker'):
            del run.alone.marker
        os.environ.pop('MULLION_TEST_URGENT', None)
        with run.alone():
            pass
        if not (os.path.isdir(lock) and Path(lock, 'pid').read_text() == str(os.getpid())):
            failures.append('a run let the lock go between two tests with no other run waiting')
        slice_, run.SLICE, turn, run.TURN = getattr(run, 'SLICE', 0), 0, run.TURN, 0
        waiting.mkdir(exist_ok=True)
        Path(waiting, str(live)).touch()
        # it lets the lock go, then waits behind the waiter that asked first instead of taking it back
        sleeps[0] = 1
        try:
            with run.alone():
                failures.append('a run took the lock back ahead of a live run that asked first')
        except Waited:
            pass
        if os.path.isdir(lock):
            failures.append('a run kept the lock past its turn while another run waited')
        Path(waiting, str(live)).unlink()
        Path(waiting, str(os.getpid())).unlink(missing_ok=True)
        run.SLICE, run.TURN = slice_, turn

        # the mark is there while the urgent run lives and gone after it
        script = (f'import importlib.util, os\n'
                  f'spec = importlib.util.spec_from_file_location("run", {sys.argv[1]!r})\n'
                  f'run = importlib.util.module_from_spec(spec); spec.loader.exec_module(run)\n'
                  f'with run.alone():\n'
                  f'    print(os.path.exists({str(urgent)!r} + "/" + str(os.getpid())))\n')
        env = dict(os.environ, MULLION_TEST_LOCK=lock, MULLION_TEST_URGENT='1')
        child = subprocess.run([sys.executable, '-c', script], env=env, capture_output=True, text=True)
        if child.stdout.strip() != 'True':
            failures.append(f'urgent run held the lock without its mark: {child.stdout!r} {child.stderr!r}')
        if list(urgent.glob('*')):
            failures.append(f'urgent run left its mark: {[p.name for p in urgent.glob("*")]}')

        # a thread waits for a lock a live process holds while the main thread waits for it, as run.py's pool does
        os.mkdir(lock)
        Path(lock, 'pid').write_text(str(live))
        script = (f'import importlib.util, threading\n'
                  f'spec = importlib.util.spec_from_file_location("run", {sys.argv[1]!r})\n'
                  f'run = importlib.util.module_from_spec(spec); spec.loader.exec_module(run)\n'
                  f'waiter = threading.Thread(target=lambda: run.alone().__enter__())\n'
                  f'waiter.start()\n'
                  f'print("waiting", flush=True)\n'
                  f'waiter.join()\n')
        env = dict(os.environ, MULLION_TEST_LOCK=lock)
        env.pop('MULLION_TEST_URGENT', None)
        child = subprocess.Popen([sys.executable, '-c', script], env=env, stdout=subprocess.PIPE, text=True)
        child.stdout.readline()
        child.terminate()
        try:
            child.wait(30)
        except subprocess.TimeoutExpired:
            child.kill()
            child.wait()
            failures.append('a run told to end while it waited for the lock went on waiting')
        if Path(lock + '.waiting', str(child.pid)).exists():
            failures.append('a run that ended while it waited for the lock left its mark')

        # a queued runner must not start Wine before its first test gets a turn.
        wine = Path(temporary, 'wine')
        binary = wine / 'bin/wine'
        binary.parent.mkdir(parents=True)
        (wine / 'lib/wine/aarch64-windows').mkdir(parents=True)
        commands = Path(lock + '.commands')
        binary.write_text("""#!/bin/sh
echo "$1 $2 $(cat "$MULLION_TEST_LOCK/pid" 2>/dev/null) $PPID" >> "$MULLION_TEST_LOCK.commands"
touch "$MULLION_TEST_LOCK.waiting/$PPID"
if [ "$1" = cmd.exe ]; then printf '>'; cat >/dev/null; fi
""")
        binary.chmod(0o700)
        args = SimpleNamespace(wine=wine, build=[wine], prefix=wine / 'prefix', no_install=True, compilers=None,
                               validate=False, validate_shaders=False)
        sleeps[0] = 0
        try:
            with run.session(args):
                failures.append('Wine setup did not wait for a live owner')
        except Waited:
            pass
        if commands.exists():
            failures.append(f'Wine commands started while another job held the lock: {commands.read_text()}')
            commands.unlink()
        Path(lock, 'pid').unlink()
        os.rmdir(lock)

        # end the turn after each setup step, so an earlier command cannot admit a later one.
        run.SLICE = run.TURN = 0
        with run.session(args) as (_, binary, base):
            run.machines(binary, base, {'x86_64'})
            if run.HOLDERS.count:
                failures.append('Wine setup held a turn while waiting for the tests')
            with run.alone():
                pass
        if Path(lock).exists():
            failures.append('Wine installation unlocked before its GPU turn ended')
        calls = commands.read_text().splitlines()
        expected = ['wineboot -u', 'reg add', 'cmd.exe /d', 'reg query']
        if calls != [f'{command} {os.getpid()} {os.getpid()}' for command in expected]:
            failures.append(f'Wine setup command, lock owner and parent process: {calls}')
        os.environ['MULLION_TEST_URGENT'] = '1'
        with run.session(args):
            pass
        if Path(lock).exists() or list(urgent.glob('*')):
            failures.append('urgent session held the GPU queue after unlocking Wine')
    for failure in failures:
        print(f'wrong: {failure}')
    print(f'{"failed" if failures else "passed"}: {len(failures)} wrong results')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
