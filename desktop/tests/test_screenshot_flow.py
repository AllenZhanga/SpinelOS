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
if name=='grim':
    if os.environ.get('SHOT_CAPTURE_FAIL'): sys.exit(1)
    Path(sys.argv[-1]).write_bytes(b'RAW PRIVATE SCREENSHOT')
elif name=='spinel-screenshot-editor':
    if sys.argv[1]=='--select-area':
        assert Path(sys.argv[2]).read_bytes()==b'RAW PRIVATE SCREENSHOT'
        if os.environ.get('SHOT_CANCEL_REGION'): sys.exit(2)
        if os.environ.get('SHOT_REGION_FAIL'): sys.exit(1)
        Path(sys.argv[3]).write_bytes(b'FROZEN REGION WITH MENU')
        sys.exit(0)
    assert Path(sys.argv[1]).read_bytes() in (b'RAW PRIVATE SCREENSHOT',b'FROZEN REGION WITH MENU')
    if os.environ.get('SHOT_PARTIAL_FAIL'):
        Path(sys.argv[2]).write_bytes(b'PARTIAL IMAGE')
        sys.exit(1)
    if os.environ.get('SHOT_EDITOR_EXIT'): sys.exit(int(os.environ['SHOT_EDITOR_EXIT']))
    if not os.environ.get('SHOT_EMPTY_OUTPUT'): Path(sys.argv[2]).write_bytes(b'FLATTENED ANNOTATED PNG')
elif name=='wl-copy':
    if os.environ.get('SHOT_CLIPBOARD_FAIL'): sys.exit(1)
    (root/'clipboard').write_bytes(sys.stdin.buffer.read())
'''
    for name in ['grim','spinel-screenshot-editor','wl-copy','notify-send','sleep']:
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
    assert [c[0] for c in calls[:3]]==['grim','spinel-screenshot-editor','spinel-screenshot-editor']
    assert calls[0][1:3]==['-l','1'] and calls[1][1]=='--select-area'
    assert next(iter(saved)).stat().st_mode & 0o777 == 0o600
    saved,_=run('full','--annotate'); assert len(saved)==1
    for flags,ok in [({'SHOT_CANCEL_REGION':'1'},True),({'SHOT_EDITOR_EXIT':'2'},True),
                     ({'SHOT_REGION_FAIL':'1'},False),
                     ({'SHOT_EDITOR_EXIT':'1'},False),({'SHOT_CAPTURE_FAIL':'1'},False),
                     ({'SHOT_EMPTY_OUTPUT':'1'},False),({'SHOT_PARTIAL_FAIL':'1'},False)]:
        saved,_=run('area',ok=ok,**flags)
        assert not saved and not (root/'clipboard').exists(),flags
    saved,calls=run('--raw','full')
    assert len(saved)==1 and (root/'clipboard').read_bytes()==b'RAW PRIVATE SCREENSHOT'
    assert not any(c[0]=='spinel-screenshot-editor' for c in calls)
    saved,calls=run('--raw','area')
    assert len(saved)==1 and (root/'clipboard').read_bytes()==b'FROZEN REGION WITH MENU'
    assert len([c for c in calls if c[0]=='spinel-screenshot-editor'])==1
    saved,calls=run('--raw','full','--delay','3')
    assert len(saved)==1 and [c[0] for c in calls[:2]]==['sleep','grim']
    for delay in ('-1','11','1;echo invalid','1.5',''):
        saved,_=run('--delay',delay,ok=False); assert not saved
    saved,calls=run('full',SHOT_CLIPBOARD_FAIL='1')
    assert len(saved)==1 and not (root/'clipboard').exists()
    assert calls[-1][5]=='截图已保存'
    saved,_=run('nonsense',ok=False); assert not saved
    (tools/'spinel-screenshot-editor').unlink()
    saved,_=run('area',ok=False); assert not saved and not (root/'clipboard').exists()
print('PASS screenshot capture, annotated clipboard, cancel/failure privacy, explicit raw mode and unique output names')
