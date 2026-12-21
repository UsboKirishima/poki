#!/usr/bin/env python3
# Integration test: start pokid with temp runtime dir and exercise CLI.
import os, struct, subprocess, tempfile, time, signal, pathlib, stat

ROOT = pathlib.Path(__file__).resolve().parents[1]
BIN_DIR = pathlib.Path(os.environ.get('POKI_BIN_DIR', ROOT / 'build'))
POKID = BIN_DIR / 'pokid'
POKI = BIN_DIR / 'poki'

def run(cmd, env, check=True):
    p = subprocess.run(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    if check and p.returncode != 0:
        print(p.stdout)
        raise SystemExit(f'command failed: {cmd}')
    return p

def write_fixture(path, with_speech):
    """Write 30 canonical 20 ms frames: 10 silent, 10 speech, 10 silent."""
    samples = []
    for frame in range(30):
        value = 8000 if (with_speech and 10 <= frame < 20) else 0
        samples.extend([value] * 320)
    data = struct.pack(f'<{len(samples)}h', *samples)
    path.write_bytes(data)


def start_daemon(env, extra_args=None):
    cmd = [str(POKID)] + (extra_args or [])
    proc = subprocess.Popen(cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    sock = pathlib.Path(env['XDG_RUNTIME_DIR']) / 'poki' / 'pokid.sock'
    for _ in range(100):
        if sock.exists():
            break
        time.sleep(0.05)
    assert sock.exists(), 'socket not created'
    return proc, sock


def stop_daemon(proc):
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=2)
    except subprocess.TimeoutExpired:
        proc.kill()
        raise SystemExit('daemon did not exit on SIGTERM')


def test_listen():
    """Exercise push-to-talk capture with the deterministic fake backend."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        tmp = pathlib.Path(td)
        fixture = tmp / 'fixture.pcm'
        write_fixture(fixture, True)
        conf = tmp / 'poki.conf'
        conf.write_text(
            'audio.backend fake\n'
            f'audio.device {fixture}\n'
            'audio.sample_rate 16000\n'
            'audio.channels 1\n'
            'audio.format s16le\n'
            'vad.calibration_ms 40\n'
            'vad.min_speech_ms 40\n'
            'vad.hangover_ms 100\n'
            'vad.adapt_noise no\n'
            'listen.timeout_ms 5000\n'
        )
        proc, sock = start_daemon(env, ['--config', str(conf)])
        try:
            assert stat.S_IMODE(sock.stat().st_mode) == 0o600
            p = run([str(POKI), 'listen'], env)
            assert 'result=speech' in p.stdout, p.stdout
            assert 'speech_starts=1' in p.stdout, p.stdout
            assert 'speech_ends=1' in p.stdout, p.stdout
            p = run([str(POKI), 'status'], env)
            assert 'listening=no' in p.stdout, p.stdout
            assert 'result=speech' in p.stdout, p.stdout

            # A second listen rewinds the fake fixture and succeeds again.
            p = run([str(POKI), 'listen'], env)
            assert 'result=speech' in p.stdout, p.stdout

            # Silence-only fixture reaches EOS without speech.
            write_fixture(fixture, False)
            p = run([str(POKI), 'listen'], env)
            assert 'result=no_speech' in p.stdout, p.stdout

            # JSON output stays valid and reports the same result.
            p = run([str(POKI), '--json', 'listen'], env)
            assert '"ok":true' in p.stdout, p.stdout
            assert 'result=no_speech' in p.stdout, p.stdout

            # Muting rejects a new listen session.
            run([str(POKI), 'mute'], env)
            p = run([str(POKI), 'listen'], env, check=False)
            assert p.returncode != 0
            assert 'error=muted' in p.stdout, p.stdout
            run([str(POKI), 'unmute'], env)
        finally:
            stop_daemon(proc)


def test_invalid_audio_config():
    """An invalid audio.format must fail startup with a clear message."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        conf = pathlib.Path(td) / 'bad.conf'
        conf.write_text('audio.format bogus\n')
        p = run([str(POKID), '--config', str(conf)], env, check=False)
        assert p.returncode != 0
        assert 'audio.format' in p.stdout, p.stdout


def main():
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        # start daemon
        proc = subprocess.Popen([str(POKID)], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        sock = pathlib.Path(td) / 'poki' / 'pokid.sock'
        for _ in range(100):
            if sock.exists():
                break
            time.sleep(0.05)
        assert sock.exists(), 'socket not created'
        st = sock.stat()
        assert stat.S_IMODE(st.st_mode) == 0o600
        d = pathlib.Path(td) / 'poki'
        assert stat.S_IMODE(d.stat().st_mode) == 0o700

        p = run([str(POKI), 'ping'], env)
        assert 'pong' in p.stdout
        p = run([str(POKI), 'status'], env)
        assert 'IDLE' in p.stdout or 'state=IDLE' in p.stdout
        p = run([str(POKI), 'mute'], env)
        assert 'MUTED' in p.stdout
        p = run([str(POKI), 'unmute'], env)
        assert 'IDLE' in p.stdout

        # shutdown
        run([str(POKI), 'status'], env) # ensure still up
        stop_daemon(proc)
    test_listen()
    test_invalid_audio_config()
    print('ok')

if __name__ == '__main__':
    main()
