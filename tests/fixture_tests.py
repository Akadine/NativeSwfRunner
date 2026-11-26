"""Fixture assertions on the shared debug-state scalar surface, runnable on either engine.

    python3 tests/fixture_tests.py --runner ruffle
    python3 tests/fixture_tests.py --runner nsr
    python3 tests/fixture_tests.py --runner both [--fixture NAME] [--tol T]

The expectations live beside each fixture as `tests/fixtures/<stem>.assertions.json`
(emitted by `tests/emit_assertions.py`), so the SAME assertions can be checked against
the reference worker (assumption audit) and against NSR (engine fix). Pins that reach
NSR-internal state (object walks, `__timeline*` stamps, session pause flags, rendered
pixels, decoded action bytes) stay in `runtime_tests.cpp`; they are NSR-ONLY.

Assertion JSON shape: {"stages": [{"ticks": N, "checks": [[kind, key, expected], ...]}]}
with kinds '=', '~' (1e-2), '>' (greater), 'bool' (truthiness), 'has', 'no',
'has*' (prefix present), 'no*' (prefix absent). `ticks` is one-frame advances since
the previous stage.
"""

import json
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path('/home/Spidey1980/GithubProjects/NativeSwfRunner')
REFERENCE_WORKER = ROOT.parent / 'RuffleTrace/target/debug/examples/avm1_debug_worker'
NSR_WORKER = ROOT / 'build-container/native-swf-runner'
FIXTURE_DIR = ROOT / 'tests/fixtures'

def load_assertions():
    """fixture name -> stages, from the per-fixture assertion metadata."""
    table = {}
    for path in sorted(FIXTURE_DIR.glob('*.assertions.json')):
        fixture = path.name.replace('.assertions.json', '.swf')
        table[fixture] = json.loads(path.read_text())['stages']
    return table

def header_frame_rate_raw(path):
    """The header's frame-rate U16 (LE, byte-aligned after the bit-packed stage RECT).

    `tests/make_fixtures.py` packs the RECT bits in canon LSB-first order, so the
    NBits count is the low 5 bits of the first body byte; the U16 itself is
    little-endian at the byte after the RECT bits.
    """
    with path.open('rb') as handle:
        head = handle.read(32)
    bits = ''.join(format(byte, '08b') for byte in head[8:])
    n = int(bits[3:8], 2)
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
    if kind == 'nsr':
        argv = [str(NSR_WORKER), '--worker', str(game)]
        env = dict(os.environ, QT_QPA_PLATFORM='offscreen')
    else:
        worker_json = ROOT / 'debug-tmp/leo56/worker.json'
        config = json.loads(worker_json.read_text())
        config['swf'] = str(game.relative_to(ROOT))
        worker_json.write_text(json.dumps(config))
        argv = [str(REFERENCE_WORKER), str(ROOT)]
        env = dict(os.environ)
    proc = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, env=env)

    def read_json():
        while True:
            line = proc.stdout.readline()
            if not line:
                return None
            text = line.decode('utf-8', 'replace').strip()
            if text.startswith('{'):
                return json.loads(text)

    def send(obj):
        proc.stdin.write((json.dumps(obj) + '\n').encode())
        proc.stdin.flush()

    # The preamble (`READY`) is not JSON; send negotiate first and let read_json skip it.
    send({'command': 'negotiate', 'frames': 'metadata-only'})
    read_json()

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

    # Stage ticks are ROOT-CLOCK FRAMES on an ABSOLUTE timeline from the load frame:
    # calibrate the engine's own frames/second with a one-second probe (only when the
    # fixture advances at all), then tick at exactly one calibrated frame.
    load_frame = root_frame(dump())
    if any(stage['ticks'] > 0 for stage in stages):
        probe = root_frame(dump())
        elapsed = 0.0
        moved = 0.0
        while moved < 1 and elapsed < 2.0:
            tick(0.4)
            elapsed += 0.4
            moved = root_frame(dump()) - probe
        fps = moved / elapsed if moved >= 1 else 2.0
        dt = 0.9 / fps
        cumulative = 0
        states = []
        for stage in stages:
            cumulative += stage['ticks']
            target = load_frame + cumulative
            guard = 0
            while root_frame(dump()) < target and guard < 8 * (stage['ticks'] + 2):
                tick(dt * 0.9)
                guard += 1
            states.append(dump())
    else:
        states = [dump() for _ in stages]
    send({'command': 'quit'})
    proc.wait(timeout=10)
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
            if kind == '>':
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

def main():
    args = sys.argv[1:]
    runner = 'both'
    only = None
    tol = 1e-6
    for index, value in enumerate(args):
        if value == '--runner':
            runner = args[index + 1]
        elif value == '--fixture':
            only = args[index + 1]
        elif value == '--tol':
            tol = float(args[index + 1])
    engines = {'nsr': ['nsr'], 'ruffle': ['ruffle'], 'both': ['nsr', 'ruffle']}[runner]
    table = load_assertions()
    fixtures = [only] if only else sorted(table)
    total_fail = 0
    for fixture in fixtures:
        stages = table[fixture]
        for kind in engines:
            try:
                states = run_engine(kind, fixture, stages)
            except Exception as error:  # worker died: report, keep sweeping
                print('%s [%s] CRASH: %s' % (fixture, kind, error))
                total_fail += 1
                continue
            for stage, state in zip(stages, states):
                for fail in check_state(state, stage['checks'], tol):
                    print('%s [%s] %s' % (fixture, kind, fail))
                    total_fail += 1
    print('fixture_tests: %d fixtures x %d engines, %d failures' %
          (len(fixtures), len(engines), total_fail))
    return 1 if total_fail else 0

sys.exit(main())
