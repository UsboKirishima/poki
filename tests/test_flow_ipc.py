#!/usr/bin/env python3
# Integration test: start pokid with temp runtime dir and exercise CLI.
import json, os, struct, subprocess, tempfile, time, signal, pathlib, stat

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
    return proc.stdout.read() if proc.stdout else ''


def write_test_model(path, label):
    """Write a minimal valid native STT model: 26 -> 1 softmax, label fixed."""
    label_bytes = label.encode('utf-8')
    data = b'POKISTT1'
    data += struct.pack('<IIII', 1, 26, 1, 1)       # version, features, labels, layers
    data += struct.pack('<III', 26, 1, 2)           # 26 -> 1, softmax
    data += struct.pack('<H', len(label_bytes)) + label_bytes
    data += struct.pack('<f', 0.0)                  # bias
    data += struct.pack('<26f', *([0.0] * 26))      # weights
    path.write_bytes(data)


def test_listen():
    """Exercise push-to-talk capture with the deterministic fake backend."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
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


def test_listen_with_stt():
    """Transcribe through the native engine and check JSON escaping/privacy."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        tmp = pathlib.Path(td)
        fixture = tmp / 'fixture.pcm'
        write_fixture(fixture, True)
        model = tmp / 'model.bin'
        label = 'say "hello"'
        write_test_model(model, label)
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
            'stt.engine auto\n'
            f'stt.model {model}\n'
            'stt.language it\n'
            'stt.min_confidence 50\n'
            'ui.autostart no\n'
            'ui.hide_ms 0\n'
        )
        proc, sock = start_daemon(env, ['--config', str(conf)])
        try:
            p = run([str(POKI), '--json', 'listen'], env)
            obj = json.loads(p.stdout)
            assert obj['ok'] is True, obj
            assert obj['text'] == label, obj
            assert 'result=speech' in obj['response'], obj
            assert 'stt=ok' in obj['response'], obj
            assert 'confidence=100' in obj['response'], obj
            assert 'utterance_samples=9600' in obj['response'], obj

            p = run([str(POKI), 'listen'], env)
            assert 'text=' + label in p.stdout, p.stdout
            p = run([str(POKI), 'status'], env)
            assert 'stt=ok' in p.stdout and 'confidence=100' in p.stdout, p.stdout
        finally:
            log = stop_daemon(proc)
        # INFO logs are the default; transcripts must not appear there.
        assert label not in log, log


def test_listen_executes_command_and_updates_ui():
    """Push-to-talk executes deterministic intents and publishes UI state."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        tmp = pathlib.Path(td)
        fixture = tmp / 'fixture.pcm'
        write_fixture(fixture, True)
        model = tmp / 'model.bin'
        write_test_model(model, 'che ore sono')
        conf = tmp / 'poki.conf'
        conf.write_text(
            'log_level error\n'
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
            'stt.engine auto\n'
            f'stt.model {model}\n'
            'stt.language it\n'
            'stt.min_confidence 50\n'
            'wake.enabled no\n'
            'ui.autostart no\n'
            'ui.hide_ms 0\n'
        )
        proc, sock = start_daemon(env, ['--config', str(conf)])
        try:
            p = run([str(POKI), 'listen'], env)
            assert 'result=speech' in p.stdout, p.stdout
            assert 'text=che ore sono' in p.stdout, p.stdout
            line = poll_ui(env, 'reply')
            assert ' text=Sono le ' in line and line.endswith('.'), line
        finally:
            stop_daemon(proc)


def poll_ui(env, want_mode, timeout=5.0):
    """Poll `poki ui` until the daemon publishes the requested mode."""
    deadline = time.time() + timeout
    last = ''
    while time.time() < deadline:
        p = run([str(POKI), 'ui'], env, check=False)
        last = p.stdout.strip()
        if p.returncode == 0 and f'mode={want_mode}' in last:
            return last
        time.sleep(0.02)
    raise AssertionError(f'UI never reached mode={want_mode}; last={last!r}')


def write_wake_config(tmp, fixture, model, extra=''):
    conf = tmp / 'poki.conf'
    conf.write_text(
        'log_level error\n'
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
        'stt.engine auto\n'
        f'stt.model {model}\n'
        'stt.language it\n'
        'stt.min_confidence 50\n'
        'wake.enabled yes\n'
        'wake.word poki\n'
        'ui.autostart no\n'
        'ui.hide_ms 0\n'
        + extra
    )
    # llm.max_tokens contains "token", so the loader treats configs with it as
    # secret-bearing and requires mode 0600 (same rule as provider keys).
    conf.chmod(0o600)
    return conf


def test_wake_action():
    """Wake word plus a deterministic phrase executes locally and updates UI."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        tmp = pathlib.Path(td)
        fixture = tmp / 'fixture.pcm'
        model = tmp / 'model.bin'
        write_fixture(fixture, True)
        write_test_model(model, 'Poki, che ore sono?')
        conf = write_wake_config(tmp, fixture, model)
        proc, sock = start_daemon(env, ['--config', str(conf)])
        try:
            line = poll_ui(env, 'reply')
            assert line.startswith('seq='), line
            assert ' text=Sono le ' in line and line.endswith('.'), line
            p = run([str(POKI), '--json', 'ui'], env)
            obj = json.loads(p.stdout)
            assert obj['ok'] is True and obj['cmd'] == 'ui', obj
            assert 'mode=reply' in obj['response'], obj
            p = run([str(POKI), 'status'], env)
            assert 'mode=wake' in p.stdout, p.stdout
        finally:
            stop_daemon(proc)


def test_wake_unknown_without_llm():
    """Unmatched speech with llm.enabled=no produces a safe error card."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        tmp = pathlib.Path(td)
        fixture = tmp / 'fixture.pcm'
        model = tmp / 'model.bin'
        write_fixture(fixture, True)
        write_test_model(model, 'poki raccontami una storia')
        conf = write_wake_config(tmp, fixture, model, 'llm.enabled no\n')
        proc, sock = start_daemon(env, ['--config', str(conf)])
        try:
            line = poll_ui(env, 'error')
            assert 'Comando non riconosciuto' in line, line
        finally:
            stop_daemon(proc)


def test_wake_llm_mock():
    """Wake + open question goes to an opt-in local OpenAI-compatible mock."""
    import http.server, threading

    requests = []

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def do_POST(self):
            n = int(self.headers.get('Content-Length', '0'))
            body = self.rfile.read(n)
            requests.append((self.path, self.headers.get('Authorization'), body))
            out = json.dumps({
                'choices': [{'message': {'role': 'assistant',
                                         'content': 'Risposta mock: 42'}}]
            }).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(out)))
            self.end_headers()
            self.wfile.write(out)

    server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        with tempfile.TemporaryDirectory() as td:
            env = os.environ.copy()
            env['XDG_RUNTIME_DIR'] = td
            env['XDG_CONFIG_HOME'] = td
            env.pop('POKI_LOCAL_API_KEY', None)
            tmp = pathlib.Path(td)
            fixture = tmp / 'fixture.pcm'
            model = tmp / 'model.bin'
            write_fixture(fixture, True)
            write_test_model(model, 'poki raccontami una barzelletta')
            extra = (
                'llm.enabled yes\n'
                'llm.provider local\n'
                'llm.model mock\n'
                f'llm.base_url http://127.0.0.1:{port}/v1\n'
                'llm.max_tokens 64\n'
                'llm.timeout_ms 5000\n'
            )
            conf = write_wake_config(tmp, fixture, model, extra)
            proc, sock = start_daemon(env, ['--config', str(conf)])
            try:
                line = poll_ui(env, 'reply')
                assert 'Risposta mock: 42' in line, line
                assert requests, 'mock LLM never called'
                path, auth, body = requests[0]
                assert path == '/v1/chat/completions', path
                assert auth is None, auth
                req = json.loads(body.decode())
                assert req['model'] == 'mock', req
                assert 'raccontami una barzelletta' in req['messages'][1]['content'], req
            finally:
                stop_daemon(proc)
    finally:
        server.shutdown()
        server.server_close()


def test_default_config_path():
    """Without --config, pokid loads $XDG_CONFIG_HOME/poki/poki.conf."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        confdir = pathlib.Path(td) / 'poki'
        confdir.mkdir()
        (confdir / 'poki.conf').write_text('audio.format bogus\n')
        p = run([str(POKID)], env, check=False)
        assert p.returncode != 0 and 'audio.format' in p.stdout, p.stdout


def test_llm_requires_curl_build():
    """Enabling LLM in a build without libcurl fails startup clearly."""
    if os.environ.get('POKI_WITH_CURL') == '1':
        return
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        conf = pathlib.Path(td) / 'llm.conf'
        conf.write_text('llm.enabled yes\n')
        p = run([str(POKID), '--config', str(conf)], env, check=False)
        assert p.returncode != 0 and 'WITH_CURL=1' in p.stdout, p.stdout


def test_gui_cli_flags():
    """When built, poki-gui exposes help/version and rejects bad options."""
    if os.environ.get('POKI_WITH_GUI') != '1':
        return
    gui = str(BIN_DIR / 'poki-gui')
    p = run([gui, '--version'], os.environ.copy())
    assert 'poki-gui ' in p.stdout, p.stdout
    p = run([gui, '--help'], os.environ.copy())
    assert '--socket' in p.stdout and '--exit-on-disconnect' in p.stdout, p.stdout
    p = run([gui, '--bogus'], os.environ.copy(), check=False)
    assert p.returncode == 2 and 'bogus' in p.stdout, p.stdout


def test_invalid_llm_config():
    """Unsafe base URLs and unknown providers fail startup clearly."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        for name, text, needle in [
            ('bad-url.conf', 'llm.enabled yes\nllm.provider local\nllm.base_url http://example.com/v1\n', 'llm.base_url'),
            ('bad-provider.conf', 'llm.provider nope\n', 'llm.provider'),
            ('bad-model.conf', 'llm.model bad/model\n', 'llm.model'),
            ('bad-wake.conf', 'wake.word ???\n', 'wake.word'),
        ]:
            conf = pathlib.Path(td) / name
            conf.write_text(text)
            p = run([str(POKID), '--config', str(conf)], env, check=False)
            assert p.returncode != 0 and needle in p.stdout, (name, p.stdout)


def test_invalid_stt_engine_config():
    """An unknown stt.engine must fail startup with a clear message."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        conf = pathlib.Path(td) / 'bad-stt.conf'
        conf.write_text('stt.engine bogus\n')
        p = run([str(POKID), '--config', str(conf)], env, check=False)
        assert p.returncode != 0
        assert 'stt.engine' in p.stdout, p.stdout


def test_invalid_stt_language_config():
    """An invalid stt.language must fail startup with a clear message."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        conf = pathlib.Path(td) / 'bad-language.conf'
        conf.write_text('stt.language it-IT\n')
        p = run([str(POKID), '--config', str(conf)], env, check=False)
        assert p.returncode != 0
        assert 'stt.language' in p.stdout, p.stdout


def test_invalid_audio_config():
    """An invalid audio.format must fail startup with a clear message."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
        conf = pathlib.Path(td) / 'bad.conf'
        conf.write_text('audio.format bogus\n')
        p = run([str(POKID), '--config', str(conf)], env, check=False)
        assert p.returncode != 0
        assert 'audio.format' in p.stdout, p.stdout


def test_auth_cli():
    """Exercise credential storage and masking through the CLI (no daemon)."""
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_CONFIG_HOME'] = td
        for var in ('OPENAI_API_KEY', 'ANTHROPIC_API_KEY', 'GEMINI_API_KEY',
                    'DEEPSEEK_API_KEY', 'XAI_API_KEY', 'POKI_LOCAL_API_KEY'):
            env.pop(var, None)
        cred_dir = pathlib.Path(td) / 'poki'
        cred_file = cred_dir / 'credentials'

        p = run([str(POKI), 'auth', 'path'], env)
        assert str(cred_file) in p.stdout, p.stdout
        p = run([str(POKI), 'auth', 'list'], env)
        assert 'missing' in p.stdout, p.stdout
        assert 'not-required' in p.stdout, p.stdout

        secret = 'sk-test-secret-123456'
        p = subprocess.run([str(POKI), 'auth', 'set', 'openai'], env=env,
                           input=secret + '\n', stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        assert p.returncode == 0, p.stdout
        assert secret not in p.stdout, p.stdout
        assert stat.S_IMODE(cred_file.stat().st_mode) == 0o600
        assert stat.S_IMODE(cred_dir.stat().st_mode) == 0o700
        assert f'provider openai api_key {secret}' in cred_file.read_text()

        p = run([str(POKI), 'auth', 'list'], env)
        assert 'configured (file, bearer, ****3456)' in p.stdout, p.stdout
        p = run([str(POKI), '--json', 'auth', 'list'], env)
        assert '"id":"openai"' in p.stdout and '"source":"file"' in p.stdout, p.stdout

        # Claude alias stores under the canonical anthropic id.
        p = subprocess.run([str(POKI), 'auth', 'set', 'claude'], env=env,
                           input='sk-ant-secret-abcdef\n', stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        assert p.returncode == 0, p.stdout
        assert 'provider anthropic api_key sk-ant-secret-abcdef' in cred_file.read_text()

        # Environment fallback is visible when the file has no entry.
        env_env = env.copy()
        env_env['GEMINI_API_KEY'] = 'gem-env-secret-7890'
        p = run([str(POKI), '--json', 'auth', 'list'], env_env)
        assert '"id":"gemini"' in p.stdout and '"source":"env"' in p.stdout, p.stdout

        p = run([str(POKI), 'auth', 'remove', 'openai'], env)
        assert 'removed credentials for openai' in p.stdout, p.stdout
        assert 'provider openai' not in cred_file.read_text()
        p = run([str(POKI), 'auth', 'remove', 'openai'], env)
        assert 'no stored credentials for openai' in p.stdout, p.stdout

        # Unknown provider and malformed stdin keys fail.
        p = run([str(POKI), 'auth', 'set', 'bogus'], env, check=False)
        assert p.returncode != 0 and 'unknown provider' in p.stdout, p.stdout
        p = subprocess.run([str(POKI), 'auth', 'set', 'openai'], env=env,
                           input='bad key with spaces\n', stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True)
        assert p.returncode != 0, p.stdout

        # Loose permissions are rejected on load.
        cred_file.chmod(0o644)
        p = run([str(POKI), 'auth', 'list'], env, check=False)
        assert p.returncode != 0 and '0600' in p.stdout, p.stdout


def main():
    with tempfile.TemporaryDirectory() as td:
        env = os.environ.copy()
        env['XDG_RUNTIME_DIR'] = td
        env['XDG_CONFIG_HOME'] = td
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
    test_listen_with_stt()
    test_listen_executes_command_and_updates_ui()
    test_wake_action()
    test_wake_unknown_without_llm()
    if os.environ.get('POKI_WITH_CURL') == '1':
        test_wake_llm_mock()
    test_default_config_path()
    test_llm_requires_curl_build()
    test_gui_cli_flags()
    test_invalid_llm_config()
    test_invalid_stt_engine_config()
    test_invalid_stt_language_config()
    test_invalid_audio_config()
    test_auth_cli()
    print('ok')

if __name__ == '__main__':
    main()
