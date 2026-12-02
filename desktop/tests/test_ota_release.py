#!/usr/bin/env python3
"""Exercise real signed update checks and release guards in private trees."""
import argparse
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

p = argparse.ArgumentParser()
p.add_argument('--repo', type=Path, required=True)
a = p.parse_args()
repo = a.repo.resolve()

with tempfile.TemporaryDirectory(prefix='spinel-ota-review-') as temporary:
    root = Path(temporary)
    server, tools, home = root / 'server', root / 'bin', root / 'home'
    for directory in (server, tools, home):
        directory.mkdir()
    private, public = root / 'private.pem', root / 'public.pem'
    def run(*args, **kwargs):
        return subprocess.run(args, check=True, capture_output=True, **kwargs)
    run('openssl', 'genpkey', '-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:P-256', '-out', str(private))
    run('openssl', 'pkey', '-in', str(private), '-pubout', '-out', str(public))
    version = root / 'version'
    version.write_text('0.1.244-deadbee\n')
    # Only fixed system paths are redirected; all update logic and real crypto
    # execute unchanged. No system installer, actual relay login or sudo runs.
    updater = root / 'spinel-update'
    source = (repo / 'archiso/airootfs/usr/local/bin/spinel-update').read_text()
    source = source.replace('OTA_CONF="/etc/spinelos/ota.conf"', 'OTA_CONF=' + repr(str(root / 'absent.conf')))
    source = source.replace('VERSION_FILE="/etc/spinelos/version"', 'VERSION_FILE=' + repr(str(version)))
    updater.write_text(source)
    (tools / 'getent').write_text('#!/bin/sh\nprintf "spinel-test:x:1000:1000::%s:/bin/sh\\n" "$HOME"\n')
    (tools / 'sudo').write_text('#!/bin/sh\necho unexpected-sudo > "$HOME/sudo-called"\nexit 91\n')
    for file in tools.iterdir():
        file.chmod(0o700)
    env = dict(os.environ, HOME=str(home), SUDO_USER='spinel-test', SPINEL_OTA_PUBKEY=str(public),
               PATH=str(tools) + ':' + os.environ['PATH'])
    env.pop('SPINEL_OTA_URL', None)
    def manifest(offered):
        (server / 'latest.json').write_text(json.dumps(dict(version=offered, commit='1234567', built_at='2026-11-29T00:00:00Z',
            bundle='spinelos-ota-test.tar.zst', sha256='a' * 64, size_bytes=42, notes='private test')))
        run('openssl', 'dgst', '-sha256', '-sign', str(private), '-out', str(server / 'latest.json.sig'), str(server / 'latest.json'))
    def check(*args, success=True, **extra):
        result = subprocess.run(['bash', str(updater), *args, '--url', server.as_uri()],
                                env=dict(env, **extra), capture_output=True, text=True, timeout=10)
        assert (result.returncode == 0) == success, result
        assert not (home / 'sudo-called').exists(), 'older release reached privilege escalation'
        return result
    for offered, relation, available in [
        ('0.1.168-abcdef0', 'older', False), ('0.1.244-deadbee', 'current', False),
        ('0.1.245-abcdef0', 'newer', True), ('0.2.0-abcdef0', 'newer', True),
        ('0.1.244-abcdef0', 'incomparable', False), ('rolling', 'incomparable', False),
    ]:
        manifest(offered)
        answer = json.loads(check('check', '--json').stdout)
        assert answer['update_relation'] == relation and answer['update_available'] is available, answer
        assert answer['signature'] == 'verified'
        if relation in ('older', 'incomparable'):
            check('upgrade', '--full', '--yes', success=False)
    manifest('0.1.245-abcdef0')
    answer = json.loads(check('check', '--json', success=False, SPINEL_OTA_PUBKEY=str(root / 'missing')).stdout)
    assert answer['error'] == 'signature_verification_unavailable'
    (server / 'latest.json').write_text((server / 'latest.json').read_text().replace('245', '999'))
    assert json.loads(check('check', '--json', success=False).stdout)['error'] == 'signature_invalid'
    manifest('0.1.245-abcdef0')
    (server / 'latest.json.sig').unlink()
    assert json.loads(check('check', '--json', success=False).stdout)['error'] == 'fetch_signature_failed'

    # Exercise the generated bootstrap's trust checks before any extraction or
    # installation. Only its root precondition is relaxed in this private copy.
    publisher = (repo / 'scripts/release-ota.sh').read_text()
    bootstrap = root / 'bootstrap.sh'
    bootstrap.write_text(publisher.split("<<'BOOT_EOF'\n", 1)[1].split('\nBOOT_EOF', 1)[0]
                         .replace('"${EUID}" -ne 0', '"0" -ne 0'))
    bootstrap_tools = root / 'bootstrap-bin'
    bootstrap_tools.mkdir()
    (bootstrap_tools / 'curl').write_text('''#!/usr/bin/env python3
import os,shutil,sys
from pathlib import Path
args=sys.argv[1:]
assert args[-1].startswith('https://fixture.invalid/')
shutil.copyfile(Path(os.environ['FIXTURE_SERVER'])/args[-1].rsplit('/',1)[1],args[args.index('-o')+1])
''')
    (bootstrap_tools / 'curl').chmod(0o700)
    bootstrap_env = dict(env, PATH=str(bootstrap_tools) + ':' + env['PATH'], FIXTURE_SERVER=str(server))
    manifest('0.1.245-abcdef0')
    (server / 'latest.json').write_text((server / 'latest.json').read_text() + ' ')
    answer = subprocess.run(['bash', str(bootstrap), 'https://fixture.invalid/ota', 'test', 'private-fixture'],
                            env=bootstrap_env, capture_output=True, text=True, timeout=10)
    assert answer.returncode != 0 and 'signature is invalid' in answer.stderr, answer
    answer = subprocess.run(['bash', str(bootstrap), 'https://fixture.invalid/ota', 'test', 'private-fixture'],
                            env=dict(bootstrap_env, SPINEL_OTA_PUBKEY=str(root / 'missing')), capture_output=True, text=True, timeout=10)
    assert answer.returncode != 0 and 'Restore the trusted OTA public key' in answer.stderr, answer
    answer = subprocess.run(['bash', str(bootstrap), 'http://fixture.invalid/ota', 'test', 'private-fixture'],
                            env=bootstrap_env, capture_output=True, text=True, timeout=10)
    assert answer.returncode != 0 and 'requires an authenticated HTTPS' in answer.stderr, answer

    release = root / 'release'
    (release / 'scripts').mkdir(parents=True)
    (release / 'archiso/airootfs/etc/spinelos').mkdir(parents=True)
    for name in ('release-ota.sh', 'manifest.env'):
        shutil.copy2(repo / 'scripts' / name, release / 'scripts' / name)
    tracked_public = release / 'archiso/airootfs/etc/spinelos/ota-pubkey.pem'
    shutil.copy2(public, tracked_public)
    (release / '.gitignore').write_text('.secrets/\nout/\n')
    run('git', '-C', str(release), 'init', '-q')
    run('git', '-C', str(release), 'config', 'user.name', 'OTA test')
    run('git', '-C', str(release), 'config', 'user.email', 'ota@example.invalid')
    # The private fixture is not the user's repository.
    run('git', '-C', str(release), 'add', 'scripts/release-ota.sh', 'scripts/manifest.env',
        '.gitignore', 'archiso/airootfs/etc/spinelos/ota-pubkey.pem')
    run('git', '-C', str(release), 'commit', '-qm', 'fixture')
    (tools / 'docker').write_text('#!/bin/sh\necho called > "$HOME/docker-called"\nexit 88\n')
    (tools / 'docker').chmod(0o700)
    original = tracked_public.read_bytes()
    def publish(expected=1, *args):
        (home / 'docker-called').unlink(missing_ok=True)
        result = subprocess.run(['bash', str(release / 'scripts/release-ota.sh'), '--no-upload', *args],
                                env=env, capture_output=True, text=True, timeout=10)
        assert result.returncode == expected, result
        assert tracked_public.read_bytes() == original, 'release replaced the device trust key'
        assert (home / 'docker-called').exists() == (expected == 88), result
    publish()
    assert not (release / '.secrets').exists(), 'missing private key silently generated a new identity'
    (release / '.secrets').mkdir()
    key = release / '.secrets/ota-signing-key.pem'
    run('openssl', 'genpkey', '-algorithm', 'EC', '-pkeyopt', 'ec_paramgen_curve:P-256', '-out', str(key))
    publish()
    shutil.copy2(private, key)
    (release / 'uncommitted').touch()
    publish()
    (release / 'uncommitted').unlink()
    publish(1, '--version', '../unsafe')
    publish(88)

    # Verify single-pass stage handoff delegates installation to the bundle's newer updater
    # instead of calling the running script's stale apply_stage_and_restart().
    stage_src = root / 'bundle-src'
    (stage_src / 'bin').mkdir(parents=True)
    (stage_src / 'etc/spinelos').mkdir(parents=True)
    (stage_src / 'etc/spinelos/bundle-version').write_text('0.1.999-handoff\n')
    handoff_record = root / 'handoff-record.txt'
    staged_updater = stage_src / 'bin/spinel-update'
    staged_src = (
        source.replace('if [[ "${EUID}" -ne 0 ]]; then', 'if [[ "0" -ne 0 ]]; then')
        .replace('apply_stage_and_restart() {\n',
                 f'apply_stage_and_restart() {{\n  printf "%s|%s|%s|%s|%s\\n" "${{SUBCMD}}" "${{MODE}}" "$1" "$2" "${{TARGET_USER}}" > "{handoff_record}"\n  return 0\n}}\nunused_apply_orig() {{\n')
    )
    staged_updater.write_text(staged_src)
    staged_updater.chmod(0o755)
    bundle_tar = root / 'spinelos-ota-0.1.999-handoff.tar.zst'
    subprocess.run(['tar', '--zstd', '-cf', str(bundle_tar), '-C', str(stage_src), '.'], check=True)
    outer_updater = root / 'outer-spinel-update'
    outer_src = (
        source.replace('if [[ "${EUID}" -ne 0 ]]; then', 'if [[ "0" -ne 0 ]]; then')
        .replace('apply_stage_and_restart() {\n',
                 'apply_stage_and_restart() {\n  echo "stale outer installer ran" >&2\n  return 77\n}\nunused_outer_orig() {\n')
    )
    outer_updater.write_text(outer_src)
    outer_updater.chmod(0o755)
    handoff_res = subprocess.run(['bash', str(outer_updater), 'offline', str(bundle_tar), '--full', '--yes'],
                                 env=env, capture_output=True, text=True, timeout=10)
    assert handoff_res.returncode == 0, handoff_res
    assert 'stale outer installer ran' not in handoff_res.stderr
    assert handoff_record.exists(), 'staged updater was not invoked during handoff'
    fields = handoff_record.read_text().strip().split('|')
    assert fields[0] == 'apply-staged' and fields[1] == 'full' and fields[3] == '0.1.999-handoff', fields
    assert fields[4] == 'spinel-test', fields

    # Verify same-origin token isolation and TLS fingerprint pinning in spinel-update
    tls_dir = root / 'tls-test'
    tls_tools = tls_dir / 'bin'
    tls_tools.mkdir(parents=True)
    tls_cert = tls_dir / 'relay.pem'
    tls_key = tls_dir / 'relay.key'
    run('openssl', 'req', '-x509', '-newkey', 'ec', '-pkeyopt', 'ec_paramgen_curve:P-256',
        '-nodes', '-subj', '/CN=spinel-relay', '-days', '365',
        '-keyout', str(tls_key), '-out', str(tls_cert))
    cert_fp_hex = run('openssl', 'x509', '-in', str(tls_cert), '-outform', 'DER').stdout
    import hashlib, base64
    cert_fp = 'sha256-' + hashlib.sha256(cert_fp_hex).hexdigest()
    spki_der = run('openssl', 'pkey', '-pubin', '-in', '/dev/stdin', '-outform', 'DER',
                   input=run('openssl', 'x509', '-in', str(tls_cert), '-pubkey', '-noout').stdout).stdout
    expected_pin = 'sha256//' + base64.b64encode(hashlib.sha256(spki_der).digest()).decode('ascii')

    real_openssl = shutil.which('openssl')
    (tls_tools / 'openssl').write_text(f'''#!/usr/bin/env python3
import os, sys
if len(sys.argv) >= 2 and sys.argv[1] == 's_client':
    sys.stdout.write(open(os.environ['FAKE_RELAY_CERT']).read())
    sys.exit(0)
os.execv({real_openssl!r}, ['openssl', *sys.argv[1:]])
''')
    (tls_tools / 'openssl').chmod(0o700)
    (tls_tools / 'getent').write_text('#!/bin/sh\nprintf "spinel-test:x:1000:1000::%s:/bin/sh\\n" "$HOME"\n')
    (tls_tools / 'getent').chmod(0o700)
    curl_log = tls_dir / 'curl-calls.json'
    (tls_tools / 'curl').write_text(f'''#!/usr/bin/env python3
import json, shutil, sys
from pathlib import Path
args = sys.argv[1:]
Path({str(curl_log)!r}).write_text(json.dumps(args))
url = args[-1]
out = args[args.index('-o') + 1]
name = url.rsplit('/', 1)[1]
shutil.copyfile(Path({str(server)!r}) / name, out)
''')
    (tls_tools / 'curl').chmod(0o700)

    relay_conf_dir = home / '.config/spinelos'
    relay_conf_dir.mkdir(parents=True, exist_ok=True)
    relay_conf = relay_conf_dir / 'relay.conf'
    tls_env = dict(env, PATH=str(tls_tools) + ':' + os.environ['PATH'], FAKE_RELAY_CERT=str(tls_cert))

    manifest('0.1.245-abcdef0')
    # Case 1: cross-origin HTTPS URL must NOT receive Relay token or -k
    relay_conf.write_text(f'server_addr=127.0.0.1\naccount=tester\ndevice_id=dev1\ntoken=tok-secret\nserver_fp={cert_fp}\n')
    res_cross = subprocess.run(['bash', str(updater), 'check', '--json', '--url', 'https://other-mirror.invalid/ota'],
                               env=tls_env, capture_output=True, text=True, timeout=10)
    assert res_cross.returncode == 0, res_cross
    cross_args = json.loads(curl_log.read_text())
    assert not any('tok-secret' in x or 'X-Spinel-Token' in x or 'X-Spinel-Device-ID' in x for x in cross_args), cross_args
    assert '-k' not in cross_args, cross_args

    # Case 2: same-origin Relay URL gets SPKI pin, token, and disables -L redirects
    curl_log.unlink()
    res_same = subprocess.run(['bash', str(updater), 'check', '--json'],
                              env=tls_env, capture_output=True, text=True, timeout=10)
    assert res_same.returncode == 0, res_same
    same_args = json.loads(curl_log.read_text())
    assert '--pinnedpubkey' in same_args and same_args[same_args.index('--pinnedpubkey') + 1] == expected_pin, same_args
    assert 'X-Spinel-Token: tok-secret' in same_args and '-L' not in same_args, same_args

    # Case 3: mismatched server_fp rejects before curl is ever invoked
    curl_log.unlink()
    relay_conf.write_text('server_addr=127.0.0.1:7443\naccount=tester\ndevice_id=dev1\ntoken=tok-secret\nserver_fp=sha256-' + ('0' * 64) + '\n')
    res_bad_fp = subprocess.run(['bash', str(updater), 'check', '--json'],
                                env=tls_env, capture_output=True, text=True, timeout=10)
    assert res_bad_fp.returncode != 0 and not curl_log.exists(), res_bad_fp

    # Verify atomic UI swap, Btrfs Snapper pre/post checkpoints, and rollback flow
    atomic_dir = root / 'atomic-test'
    atomic_tools = atomic_dir / 'bin'
    atomic_tools.mkdir(parents=True)
    snap_log = atomic_dir / 'snapper.log'
    (atomic_tools / 'findmnt').write_text('#!/bin/sh\necho btrfs\n')
    (atomic_tools / 'findmnt').chmod(0o700)
    (atomic_tools / 'snapper').write_text(f'''#!/usr/bin/env python3
import sys
from pathlib import Path
Path({str(snap_log)!r}).open('a').write(' '.join(sys.argv[1:]) + '\\n')
args = sys.argv[1:]
if 'create' in args:
    print('41' if 'pre' in args else '42')
''')
    (atomic_tools / 'snapper').chmod(0o700)
    (atomic_tools / 'df').write_text('#!/bin/sh\nprintf "Filesystem 1024-blocks Used Available Capacity Mounted on\\n/dev/sda2 10485760 1048576 9437184 10%% /\\n"\n')
    (atomic_tools / 'df').chmod(0o700)

    state_dir = atomic_dir / 'state'
    ui_dest = atomic_dir / 'ui-live'
    ui_dest.mkdir()
    (ui_dest / 'index.html').write_text('v1-ui\n')
    stage_ui = atomic_dir / 'stage'
    (stage_ui / 'ui').mkdir(parents=True)
    (stage_ui / 'ui/index.html').write_text('v2-ui\n')
    atomic_ver = atomic_dir / 'version'
    atomic_ver.write_text('0.1.244-old\n')

    atomic_updater = atomic_dir / 'spinel-update'
    orig_source = (repo / 'archiso/airootfs/usr/local/bin/spinel-update').read_text()
    atomic_src = (
        orig_source.replace('OTA_CONF="/etc/spinelos/ota.conf"', 'OTA_CONF=' + repr(str(root / 'absent.conf')))
        .replace('VERSION_FILE="/etc/spinelos/version"', 'VERSION_FILE=' + repr(str(atomic_ver)))
        .replace('if [[ "${EUID}" -ne 0 ]]; then', 'if [[ "0" -ne 0 ]]; then')
        .replace('if [[ -x /usr/local/bin/spinel-ime-session', 'if [[ -x /nonexistent/spinel-ime-session')
        .replace('if [[ $MODE == ui && ! -x /usr/local/bin/spinel-ime-session ]]; then', 'if false; then')
    )
    atomic_updater.write_text(atomic_src)
    atomic_updater.chmod(0o700)

    atomic_env = dict(
        env,
        PATH=str(atomic_tools) + ':' + os.environ['PATH'],
        SPINEL_STATE_DIR=str(state_dir),
        SPINEL_UI_DEST=str(ui_dest),
        SPINEL_SKIP_RESTART='1',
    )
    res_apply = subprocess.run(
        ['bash', str(atomic_updater), '--apply-staged', str(stage_ui), '0.1.245-new', '--ui-only', '--yes'],
        env=atomic_env, capture_output=True, text=True, timeout=10,
    )
    assert res_apply.returncode == 0, res_apply.stdout + res_apply.stderr
    assert (ui_dest / 'index.html').read_text() == 'v2-ui\n'
    assert atomic_ver.read_text().strip() == '0.1.245-new'
    state_json = json.loads((state_dir / 'last-upgrade.json').read_text())
    assert state_json['status'] == 'committed'
    assert state_json['pre_snapshot'] == '41' and state_json['post_snapshot'] == '42'
    snap_calls = snap_log.read_text().splitlines()
    assert any('create -t pre' in c for c in snap_calls) and any('create -t post --pre-number 41' in c for c in snap_calls)

    res_rb = subprocess.run(
        ['bash', str(atomic_updater), 'rollback', '--yes'],
        env=atomic_env, capture_output=True, text=True, timeout=10,
    )
    assert res_rb.returncode == 0, res_rb.stdout + res_rb.stderr
    assert any('undochange 41..0' in c for c in snap_log.read_text().splitlines())
    assert json.loads((state_dir / 'last-upgrade.json').read_text())['status'] == 'rolled_back'

print('PASS signed OTA ordering, downgrade refusal, missing/invalid trust rejection and non-mutating release key/provenance guards')
