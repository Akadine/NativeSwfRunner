"""Fixture assertions on the shared debug-state scalar surface, runnable on either engine.

    python3 tests/fixture_tests.py --runner ruffle
    python3 tests/fixture_tests.py --runner nsr
    python3 tests/fixture_tests.py --runner both [--fixture NAME] [--tol T]

The scalar expectations for NativeSwfRunner-authored fixtures live beside each fixture
as `tests/fixtures/<stem>.assertions.json` (emitted by `tests/emit_assertions.py`), so the
SAME assertions can be checked against the reference worker (assumption audit) and NSR
(engine fix). Imported Ruffle trace expectations live under `tests/fixtures/ruffle-import/`
and are consumed by `import_ruffle_fixtures.py`. Pins that reach
NSR-internal state (object walks, `__timeline*` stamps, session pause flags, rendered
pixels, decoded action bytes) stay in `runtime_tests.cpp`; they are NSR-ONLY.

Assertion JSON shape: {"stages": [{"inputs": [[event, x, y, pressed], ...],
                                   "ticks": N, "checks": [[kind, key, expected], ...]}]}
with kinds '=', '~' (1e-2), '>' (greater), 'bool' (truthiness), 'has', 'no',
'has*' (prefix present), 'no*' (prefix absent). `ticks` is one-frame advances since
the previous stage and `inputs` (optional, runs BEFORE the stage's ticks) is the same
command shape the duel runner sends: `event` is `mouse`/`mousemove` (with `pressed`
for `mouse`) or `key:NAME`, so a stage can press, drag, and release instead of only
waiting for frames. The special key `sound.requests` compares the ordered cue
list since the previous stage, including startup on the first stage.
"""

import json
import os
import pathlib
import select
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor
from sound_cues import SoundCues

ROOT = pathlib.Path(__file__).resolve().parents[1]
REFERENCE_WORKER = ROOT.parent / 'RuffleTrace/target/debug/examples/avm1_debug_worker'
NSR_WORKER = pathlib.Path(os.environ.get('NSR_BINARY', ROOT / 'build-container/native-swf-runner'))
FIXTURE_DIR = ROOT / 'tests/fixtures'
FIXTURE_VERSION_TABLE = ROOT / 'tests/fixture_version.txt'
try:
    WORKER_TIMEOUT_SECONDS = float(os.environ.get('NSR_FIXTURE_WORKER_TIMEOUT', '60'))
except ValueError:
    WORKER_TIMEOUT_SECONDS = 60.0


class WorkerPipeReader:
    """Read worker protocol output with a hard deadline instead of blocking forever."""

    def __init__(self, stream, proc, description, cleanup=None):
        self.stream = stream
        self.proc = proc
        self.description = description
        self.cleanup = cleanup
        self.fd = stream.fileno()
        self.buffer = bytearray()
        self.deadline = time.monotonic() + WORKER_TIMEOUT_SECONDS

    def _read_more(self):
        remaining = self.deadline - time.monotonic()
        if remaining <= 0 or not select.select([self.fd], [], [], max(0.0, remaining))[0]:
            if self.proc.poll() is None:
                self.proc.kill()
            try:
                self.proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                pass
            if self.cleanup:
                self.cleanup()
            raise TimeoutError('%s worker timed out after %d seconds' %
                               (self.description, int(WORKER_TIMEOUT_SECONDS)))
        chunk = os.read(self.fd, 65536)
        if chunk:
            self.buffer.extend(chunk)
            return True
        return False

    def readline(self):
        while True:
            newline = self.buffer.find(b'\n')
            if newline >= 0:
                line = bytes(self.buffer[:newline + 1])
                del self.buffer[:newline + 1]
                return line
            if not self._read_more():
                if not self.buffer:
                    return b''
                line = bytes(self.buffer)
                self.buffer.clear()
                return line

    def read_exact(self, count):
        while len(self.buffer) < count:
            if not self._read_more():
                raise EOFError('worker sent a short frame')
        data = bytes(self.buffer[:count])
        del self.buffer[:count]
        return data

def load_fixture_version_groups():
    """Read source-group membership, independent of a fixture's current header byte."""
    groups = {}
    if not FIXTURE_VERSION_TABLE.is_file():
        return groups
    for line in FIXTURE_VERSION_TABLE.read_text().splitlines():
        if not line.startswith('[Ver') or ']' not in line:
            continue
        marker, remainder = line.split(']', 1)
        try:
            version = int(marker[4:])
        except ValueError:
            continue
        fixture = remainder.split('[Ver', 1)[0]
        if fixture.endswith('.swf'):
            groups.setdefault(version, set()).add(fixture)
    return groups

def load_negative_fixture_names():
    """Names explicitly marked non-playable in the generated version index."""
    if not FIXTURE_VERSION_TABLE.is_file():
        return set()
    negative = set()
    for line in FIXTURE_VERSION_TABLE.read_text().splitlines():
        if '[Negative]' not in line or ']' not in line:
            continue
        fixture = line.split(']', 1)[1].split('[Ver', 1)[0]
        if fixture.endswith('.swf'):
            negative.add(fixture)
    return negative

def load_assertions():
    """fixture name -> stages, from the per-fixture assertion metadata."""
    table = {}
    # Pinned provenance, not behaviour: these fixtures' child clocks were extracted from the runtime_te
    # sts.cpp batch-1 table (tests/emit_assertions.py:1-4) and the reference worker does not expose those
    # alias keys at all, so their expected values are not reference-pinned (see docs/AVM1_AVM2.md "Pin pr
    # ovenance for the child-goto fixtures": the reference dump for avm1-set-target-child-goto-frame-de
    # mo.swf has one currentFrame key and characterId rows 1/2, while the fixture places character 96).
    # They are skipped until their clocks are re-derived from the [avm1.step] trace channel.
    UNPINNED_CHILD_CLOCKS = {
        'avm1-ancestor-seek-stop-reentry-demo.swf',
        'avm1-child-goto-frame-demo.swf',
        'avm1-equivalent-frame-goto-demo.swf',
        'avm1-fresh-replacement-entry-restart-demo.swf',
        'avm1-placed-child-entry-defer-demo.swf',
        'avm1-reentry-order-after-seek-demo.swf',
        'avm1-seek-fresh-placement-entry-lose-demo.swf',
        'avm1-seek-fresh-placement-next-frame-entry-lose-demo.swf',
        'avm1-seek-replacement-after-remove-entry-demo.swf',
        'avm1-set-target-child-goto-frame-demo.swf',
        'avm1-set-target-place-order-demo.swf',
    }
    for path in sorted(FIXTURE_DIR.glob('*.assertions.json')):
        fixture = path.name.replace('.assertions.json', '.swf')
        if fixture in UNPINNED_CHILD_CLOCKS:
            continue
        table[fixture] = json.loads(path.read_text())['stages']
    return table

def header_frame_rate_raw(path):
    """The header's frame-rate U16 (LE, byte-aligned after the bit-packed stage RECT).

    `tests/make_fixtures.py` packs the RECT bits in big-endian bit order (the
    reference reader's order), so the NBits count reads MSB-first here; the U16
    itself is little-endian at the byte after the RECT bits.
    """
    with path.open('rb') as handle:
        head = handle.read(32)
    bits = ''.join(format(byte, '08b') for byte in head[8:])
    n = int(bits[:5], 2)
    byte = 8 + (5 + 4 * n + 7) // 8
    return int.from_bytes(head[byte:byte + 2], 'little')

def numeric_eq(actual, expected, tol):
    try:
        return abs(float(actual) - float(expected)) <= tol
    except (TypeError, ValueError):
        return str(actual) == str(expected)

def truthy(value):
    try:
        return float(value) != 0.0
    except (TypeError, ValueError):
        return bool(value)

def run_engine(kind, fixture, stages):
    """Advance one engine through the stages; return the debug-state per stage."""
    game = FIXTURE_DIR / fixture
    worker_json = None
    if kind == 'nsr':
        argv = [str(NSR_WORKER), '--worker', str(game)]
        # Match the headless reference's point coverage. Scripts can still
        # change stage quality and read back the requested sampling level.
        env = dict(os.environ, QT_QPA_PLATFORM='offscreen', NSR_DISABLE_ANTIALIASING='1')
    else:
        worker_template = ROOT / 'debug-tmp/json/worker.json'
        # The probe harness owns this config file, so it can be missing on a clean tree; a
        # missing file must not fail every fixture, only the keys the worker needs.
        worker_template.parent.mkdir(parents=True, exist_ok=True)
        try:
            config = json.loads(worker_template.read_text())
        except (FileNotFoundError, json.JSONDecodeError):
            config = {}
        config['swf'] = str(game.relative_to(ROOT))
        worker_json = worker_template.parent / 'fixture-tests' / (
            '%d-%d.json' % (os.getpid(), threading.get_ident()))
        worker_json.parent.mkdir(parents=True, exist_ok=True)
        worker_json.write_text(json.dumps(config))
        argv = [str(REFERENCE_WORKER), str(ROOT), str(worker_json.resolve())]
        env = dict(os.environ)
    capture_sounds = any(key == 'sound.requests' for stage in stages
                         for _, key, _ in stage['checks'])
    reference_log = None
    if capture_sounds and kind == 'ruffle':
        env['RUFFLE_TRACE_AUDIO'] = '1'
        reference_log = ROOT / 'debug-tmp' / 'fixture-sounds' / (fixture + '.log')
        reference_log.parent.mkdir(parents=True, exist_ok=True)
    cues = SoundCues(reference_log) if capture_sounds else None
    with open(reference_log or os.devnull, 'wb') as log:
        proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                stderr=log, env=env)
    reader = WorkerPipeReader(proc.stdout, proc, '%s %s' % (kind, fixture),
                              cleanup=(worker_json.unlink if worker_json is not None else None))

    def read_json():
        while True:
            line = reader.readline()
            if not line:
                return None
            text = line.decode('utf-8', 'replace').strip()
            if text.startswith('{'):
                reply = json.loads(text)
                if reply.get('type') != 'sound':
                    return reply
                if cues is not None:
                    cues.observe(reply)

    def send(obj):
        proc.stdin.write((json.dumps(obj) + '\n').encode())
        proc.stdin.flush()

    # The preamble (`READY`) is not JSON; send negotiate first and let read_json skip it.
    # Both workers warm one frame on negotiate. Request the binary frame explicitly and
    # consume it exactly: the reference answers png-binary even when asked for
    # metadata-only, and leaving that one image in the pipe can deadlock the next reply.
    send({'command': 'negotiate', 'frames': 'png-binary'})
    read_json()
    while True:
        frame = read_json()
        if frame is None:
            raise RuntimeError('worker exited before its warmed frame')
        if frame.get('type') == 'frame':
            break
    marker = reader.readline().split()
    if len(marker) >= 2 and marker[0].startswith(b'@FRAME'):
        remaining = int(marker[1])
        while remaining > 0:
            chunk = reader.read_exact(min(remaining, 1 << 20))
            remaining -= len(chunk)

    def dump():
        send({'command': 'debug-state'})
        while True:
            msg = read_json()
            if msg is None or msg.get('type') == 'debug-state':
                raw = (msg or {}).get('scalars', (msg or {}).get('values', {}))
                return dict(raw) if isinstance(raw, dict) else {p[0]: p[1] for p in raw}

    def root_frame(state):
        # Stage ticks follow the ROOT clock, matching runtime_tests' elapsed advances.
        return _num(state.get('avm1.clip._root.currentFrame', 0.0)) or 0.0

    def tick(seconds):
        send({'command': 'tick', 'seconds': seconds})
        read_json()

    def send_input(event, x, y, pressed):
        # One `input` command for both workers, spelled like the duel runner's
        # ProbeWorker.input: only the move event is silent, so awaiting a reply for
        # it would desync the next read.
        send({'command': 'input', 'event': event, 'x': x, 'y': y,
              'pressed': pressed, 'modifiers': 0})
        if event != 'mousemove':
            read_json()

    # Stage ticks are FRAME COUNTS, driven like the duel runner's generic probe
    # (probe_runner + generic.probe.txt: `tick = 6 dt=0.034`): one ~1/30 s command
    # advances one frame on both engines at the fixtures' 30 fps header. The reference
    # worker now runs frame 1 once before READY (its own load prime), so no driver-side
    # prime tick is needed: both engines share the load-frame clock. A stage's inputs
    # are sent before those advances, so a press/move/release route reads its scalars
    # at the same point on both engines.
    states = []
    for stage in stages:
        for event, x, y, pressed in stage.get('inputs') or ():
            send_input(event, x, y, bool(pressed))
        for _ in range(stage['ticks']):
            tick(0.034)
        state = dump()
        if cues is not None:
            state['sound.requests'] = cues.take()
        states.append(state)
    send({'command': 'quit'})
    read_json()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=2)
        if worker_json is not None:
            worker_json.unlink(missing_ok=True)
        raise TimeoutError('%s %s worker did not exit after quit' % (kind, fixture))
    if worker_json is not None:
        worker_json.unlink(missing_ok=True)
    return states

def check_state(state, checks, tol):
    """Evaluate one stage's checks; return failure strings."""
    fails = []
    for kind, key, expected in checks:
        if kind in ('=', '~', '>'):
            actual = state.get(key)
            if actual is None:
                fails.append('%s: %s missing' % (key, key))
                continue
            if key == 'sound.requests':
                ok = actual == expected
            elif kind == '>':
                ok = _num(actual) is not None and _num(actual) > expected
            else:
                ok = numeric_eq(actual, expected, tol if kind == '=' else 1e-2)
            if not ok:
                fails.append('%s: %s got %r expected %s' % (key, key, actual, expected))
        elif kind == 'bool':
            actual = state.get(key)
            if actual is None or truthy(actual) != expected:
                fails.append('%s: %s truthiness got %r want %s' % (key, key, actual, expected))
        elif kind == 'has':
            if key not in state:
                fails.append('%s: %s missing' % (key, key))
        elif kind == 'no':
            if key in state:
                fails.append('%s: %s present (want absent)' % (key, key))
        elif kind == 'has*':
            if not any(k.startswith(key) for k in state):
                fails.append('%s: no key under %s' % (key, key))
        elif kind == 'no*':
            hits = [k for k in state if k.startswith(key)]
            if hits:
                fails.append('%s: keys under %s present (%d)' % (key, key, len(hits)))
    return fails

def _num(value):
    try:
        return float(value)
    except (TypeError, ValueError):
        return None

def compare_states(nsr, ruffle, checks, tol):
    """Compare NSR and Ruffle on the fixture's existing observed scalar keys."""
    fails = []
    for kind, key, _expected in checks:
        if kind in ('has', 'no'):
            left, right = key in nsr, key in ruffle
            equal = left == right
        elif kind in ('has*', 'no*'):
            left = any(name.startswith(key) for name in nsr)
            right = any(name.startswith(key) for name in ruffle)
            equal = left == right
        elif kind == '>':
            left = nsr.get(key)
            right = ruffle.get(key)
            left_number = _num(left)
            right_number = _num(right)
            equal = ((left_number is not None and left_number > _expected) ==
                     (right_number is not None and right_number > _expected))
        elif kind == 'bool':
            left = None if key not in nsr else truthy(nsr[key])
            right = None if key not in ruffle else truthy(ruffle[key])
            equal = left == right
        else:
            left = nsr.get(key)
            right = ruffle.get(key)
            if left is None or right is None:
                equal = left is right
            elif key == 'sound.requests':
                equal = left == right
            else:
                value_tol = tol if kind == '=' else (1e-2 if kind == '~' else tol)
                equal = numeric_eq(left, right, value_tol)
        if not equal:
            fails.append('%s: NSR=%r Ruffle=%r' % (key, left, right))
    return fails

def main():
    global FIXTURE_DIR
    args = sys.argv[1:]
    if '--help' in args or '-h' in args:
        print('''Usage: python3 tests/fixture_tests.py [options]

Run fixture assertions against NSR, Ruffle, or both engines.

Options:
  --runner ENGINE   nsr, ruffle, or both (default: both)
  --fixture NAME    Run one fixture SWF by filename
  --tol VALUE       Numeric equality tolerance (default: 1e-6)
  --fixture-dir DIR Read SWFs and assertion JSON from DIR
  --maxVersion N    Include SWFs with a current header version at most N
  --onlyVersion N   Include the source fixture group N (--only-ver alias)
  --exclude NAME    Skip this fixture (repeatable; useful for known high-version hangs)
  --compare-engines Compare engines on fixture scalar keys, ignoring source-version pins
  --jobs N          Run up to N fixtures concurrently (default: 1)
  --progress        Print fixture/engine starts and completions to stderr
  -h, --help        Show this help and exit
''')
        return 0
    runner = 'both'
    only = None
    tol = 1e-6
    maxVersion = None
    onlyVersion = None
    compareEngines = False
    jobs = 1
    excluded = set()
    progress = False
    for index, value in enumerate(args):
        if value == '--runner':
            runner = args[index + 1]
        elif value == '--fixture':
            only = args[index + 1]
        elif value == '--tol':
            tol = float(args[index + 1])
        elif value == '--maxVersion':
            maxVersion = int(args[index + 1])
        elif value in ('--only-ver', '--onlyVersion'):
            onlyVersion = int(args[index + 1])
        elif value == '--fixture-dir':
            FIXTURE_DIR = pathlib.Path(args[index + 1]).resolve()
        elif value == '--exclude':
            excluded.add(args[index + 1])
        elif value == '--compare-engines':
            compareEngines = True
        elif value == '--progress':
            progress = True
        elif value == '--jobs':
            jobs = int(args[index + 1])
    engines = {'nsr': ['nsr'], 'ruffle': ['ruffle'], 'both': ['nsr', 'ruffle']}[runner]
    if compareEngines and engines != ['nsr', 'ruffle']:
        raise SystemExit('--compare-engines requires --runner both')
    if jobs < 1:
        raise SystemExit('--jobs must be at least 1')
    table = load_assertions()

    def swfVersion(fixture):
        # SWF header version byte (after the F/C/Z WS signature); unknown files
        # sort last so --maxVersion sweeps never skip them silently.
        path = FIXTURE_DIR / fixture
        if not path.exists():
            return 99
        head = path.read_bytes()[:4]
        return head[3] if head[:3] in (b'FWS', b'CWS', b'ZWS') else 99

    version_groups = load_fixture_version_groups()
    fixtures = [only] if only else sorted(table, key=lambda f: (swfVersion(f), f))
    if onlyVersion is not None and version_groups:
        group = version_groups.get(onlyVersion, set())
        fixtures = [fixture for fixture in ([only] if only else sorted(group))
                    if fixture in group]
    if maxVersion is not None:
        fixtures = [f for f in fixtures if swfVersion(f) <= maxVersion]
    if onlyVersion is not None:
        if not version_groups:
            # Compatibility for an ungenerated checkout; the full generator writes
            # fixture_version.txt and version sweeps must use that source grouping.
            fixtures = [f for f in fixtures if swfVersion(f) == onlyVersion]
    skipped_excluded = [fixture for fixture in fixtures if fixture in excluded]
    fixtures = [fixture for fixture in fixtures if fixture not in excluded]
    missing = [fixture for fixture in fixtures if not (FIXTURE_DIR / fixture).is_file()]
    if missing:
        raise SystemExit('Version table entries are missing SWFs: ' + ', '.join(missing))
    negative = load_negative_fixture_names() if onlyVersion is not None else set()
    skipped_negative = [fixture for fixture in fixtures if fixture in negative]
    fixtures = [fixture for fixture in fixtures if fixture not in negative]
    def run_fixture(fixture):
        stages = table.get(fixture, [])
        engine_states = {}
        messages = []
        failures = 0
        if progress:
            print('[fixture start] %s' % fixture, file=sys.stderr, flush=True)
        for kind in engines:
            if progress:
                print('[engine start] %s %s' % (fixture, kind),
                      file=sys.stderr, flush=True)
            try:
                states = run_engine(kind, fixture, stages)
            except Exception as error:  # worker died: report, keep sweeping
                messages.append('%s [%s] CRASH: %s' % (fixture, kind, error))
                failures += 1
                if progress:
                    print('[engine failed] %s %s: %s' % (fixture, kind, error),
                          file=sys.stderr, flush=True)
                continue
            engine_states[kind] = states
            if progress:
                print('[engine done] %s %s' % (fixture, kind),
                      file=sys.stderr, flush=True)
            if compareEngines:
                continue
            for stage, state in zip(stages, states):
                for fail in check_state(state, stage['checks'], tol):
                    messages.append('%s [%s] %s' % (fixture, kind, fail))
                    failures += 1
        if compareEngines and len(engine_states) == 2:
            for stage_index, stage in enumerate(stages):
                left = engine_states['nsr'][stage_index]
                right = engine_states['ruffle'][stage_index]
                for fail in compare_states(left, right, stage['checks'], tol):
                    messages.append('%s [duel] %s' % (fixture, fail))
                    failures += 1
        if progress:
            print('[fixture done] %s failures=%d' % (fixture, failures),
                  file=sys.stderr, flush=True)
        return messages, failures

    if jobs == 1:
        results = map(run_fixture, fixtures)
    else:
        pool = ThreadPoolExecutor(max_workers=jobs)
        results = pool.map(run_fixture, fixtures)
    total_fail = 0
    for messages, failures in results:
        for message in messages:
            print(message)
        total_fail += failures
    if jobs != 1:
        pool.shutdown(wait=True)
    print('fixture_tests: %d fixtures x %d engines, %d failures' %
          (len(fixtures), len(engines), total_fail))
    if skipped_negative:
        print('fixture_tests: skipped %d negative fixtures from version group %d' %
              (len(skipped_negative), onlyVersion))
    if skipped_excluded:
        print('fixture_tests: excluded %d requested fixtures' % len(skipped_excluded))
    return 1 if total_fail else 0

if __name__ == '__main__':
    sys.exit(main())
