#!/usr/bin/env python3
"""Verify screenshot export/cancel behavior without touching the real desktop."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import tempfile
p=argparse.ArgumentParser(); p.add_argument('--script',type=Path,required=True); a=p.parse_args()
script=a.script.resolve()
with tempfile.TemporaryDirectory(prefix='spinel-shot-flow-') as temporary:
    root=Path(temporary); tools=root/'bin'; tools.mkdir(); home=root/'home'; home.mkdir()
    runtime=root/'tmp'; runtime.mkdir()
    fake='''#!/usr/bin/python3
import json,os,sys
from pathlib import Path
root=Path(os.environ['SHOT_TEST_ROOT'])
name=Path(sys.argv[0]).name
with (root/'calls').open('a') as log: log.write(json.dumps([name,*sys.argv[1:]])+'\\n')
if name=='slurp':
    if os.environ.get('SHOT_CANCEL_REGION'): sys.exit(1)
    print('4,5 100x80')
elif name=='grim':
    if os.environ.get('SHOT_CAPTURE_FAIL'): sys.exit(1)
    Path(sys.argv[-1]).write_bytes(b'RAW PRIVATE SCREENSHOT')
elif name=='spinel-screenshot-editor':
    assert Path(sys.argv[1]).read_bytes()==b'RAW PRIVATE SCREENSHOT'
    if os.environ.get('SHOT_PARTIAL_FAIL'):
        Path(sys.argv[2]).write_bytes(b'PARTIAL IMAGE')
        sys.exit(1)
    if os.environ.get('SHOT_EDITOR_EXIT'): sys.exit(int(os.environ['SHOT_EDITOR_EXIT']))
    if not os.environ.get('SHOT_EMPTY_OUTPUT'): Path(sys.argv[2]).write_bytes(b'FLATTENED ANNOTATED PNG')
elif name=='wl-copy':
    if os.environ.get('SHOT_CLIPBOARD_FAIL'): sys.exit(1)
    (root/'clipboard').write_bytes(sys.stdin.buffer.read())
'''
    for name in ['grim','slurp','spinel-screenshot-editor','wl-copy','notify-send']:
        path=tools/name; path.write_text(fake); path.chmod(0o700)
    env=dict(os.environ,HOME=str(home),TMPDIR=str(runtime),PATH=str(tools)+':'+os.environ['PATH'],SHOT_TEST_ROOT=str(root))
    shots=home/'Pictures/Screenshots'
    def run(*args,ok=True,**flags):
        (root/'clipboard').unlink(missing_ok=True); (root/'calls').unlink(missing_ok=True)
        before=set(shots.glob('*.png'))
        result=subprocess.run(['bash',str(script),*args],env=dict(env,**flags),capture_output=True,text=True,timeout=5)
        assert (result.returncode==0)==ok,(result.stdout,result.stderr,result.returncode)
        assert not list(runtime.iterdir()),'private raw screenshot was left behind'
        calls=[json.loads(row) for row in (root/'calls').read_text().splitlines()] if (root/'calls').exists() else []
        return set(shots.glob('*.png'))-before,calls
    saved,calls=run('area')
    assert len(saved)==1 and next(iter(saved)).read_bytes()==b'FLATTENED ANNOTATED PNG'
    assert (root/'clipboard').read_bytes()==b'FLATTENED ANNOTATED PNG'
    assert any(c[:3]==['grim','-g','4,5 100x80'] for c in calls)
    assert next(iter(saved)).stat().st_mode & 0o777 == 0o600
    saved,_=run('full','--annotate'); assert len(saved)==1
    for flags,ok in [({'SHOT_CANCEL_REGION':'1'},True),({'SHOT_EDITOR_EXIT':'2'},True),
                     ({'SHOT_EDITOR_EXIT':'1'},False),({'SHOT_CAPTURE_FAIL':'1'},False),
                     ({'SHOT_EMPTY_OUTPUT':'1'},False),({'SHOT_PARTIAL_FAIL':'1'},False)]:
        saved,_=run('area',ok=ok,**flags)
        assert not saved and not (root/'clipboard').exists(),flags
    saved,calls=run('--raw','full')
    assert len(saved)==1 and (root/'clipboard').read_bytes()==b'RAW PRIVATE SCREENSHOT'
    assert not any(c[0]=='spinel-screenshot-editor' for c in calls)
    saved,calls=run('full',SHOT_CLIPBOARD_FAIL='1')
    assert len(saved)==1 and not (root/'clipboard').exists()
    assert calls[-1][5]=='截图已保存'
    saved,_=run('nonsense',ok=False); assert not saved
    (tools/'spinel-screenshot-editor').unlink()
    saved,_=run('area',ok=False); assert not saved and not (root/'clipboard').exists()
print('PASS screenshot capture, annotated clipboard, cancel/failure privacy, explicit raw mode and unique output names')
