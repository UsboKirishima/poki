#!/usr/bin/env python3
# Integration test: start pokid with temp runtime dir and exercise CLI.
import os, subprocess, tempfile, time, signal, pathlib, stat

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
        p = run([str(POKI), 'status'], env) # ensure still up
        # send shutdown via IPC (no cli command, use python? not needed) - use signals
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            raise SystemExit('daemon did not exit on SIGTERM')
        print('ok')

if __name__ == '__main__':
    main()
