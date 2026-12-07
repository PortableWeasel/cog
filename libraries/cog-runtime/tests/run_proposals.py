"""Test staged candidates against the installed-shaped operator command and real targets."""
from concurrent.futures import ThreadPoolExecutor
import fcntl
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

stage_exe, cog = map(os.path.abspath, sys.argv[1:3])
with tempfile.TemporaryDirectory() as scratch:
    root = Path(scratch)
    settings, ws = root/'settings', root/'workspace'
    settings.mkdir(mode=0o700)
    ws.mkdir(mode=0o700)
    secret = 'env:PRIVATE_PROVIDER_CREDENTIAL'
    config = {'schema-version':1,'models':{'model':{'service-id':'real-model'}},
              'providers':{'lab':{'protocol':'openai.chat-completions','base-url':'http://localhost:9001/v1',
                                  'credential-ref':secret, 'models':{'model':{}}}},
              'profiles':{'dev':{'provider':'lab','model':'model','limits':{'max-retries':1}}},
              'defaults':{'profile':'dev'}}
    file = settings/'settings.json'
    file.write_text(json.dumps(config))
    original = file.read_bytes()
    def run(args, text=None, failure=None):
        out = subprocess.run([str(x) for x in args],input=text,text=True,capture_output=True,timeout=12)
        assert not out.stderr and secret not in out.stdout,(out.returncode,out.stderr)
        value = json.loads(out.stdout)
        if failure is None:
            assert out.returncode==0,(args,value)
        else:
            assert out.returncode and value['code']==failure,(args,value,failure)
        return value
    def stage(kind, name, value, failure=None):
        result = run([stage_exe,settings,ws,'first',kind,name],value,failure)
        if failure is None:
            assert list(result)==['id'] and re.fullmatch('[0-9a-f]{32}',result['id'])
            return result['id']
    def review(action, *args, session='first', workspace=ws, failure=None):
        return run([cog,'proposal','--settings-dir',settings,'--workspace',workspace,
                    '--session',session,action,*args],failure=failure)
    key = 'profiles.dev.limits.max-retries'
    setting = stage('setting',key,'2')
    assert file.read_bytes()==original and not list(settings.glob('draft-proposal-*'))
    proposal_dir=settings/'.proposals'
    assert not (proposal_dir.stat().st_mode & 0o077) and not ((proposal_dir/setting).stat().st_mode & 0o077)
    assert secret.encode() not in (proposal_dir/setting).read_bytes()
    for lock_path in (proposal_dir, settings/'.settings.lock'):
        descriptor = os.open(lock_path, os.O_RDONLY)
        try:
            fcntl.flock(descriptor, fcntl.LOCK_EX)
            stage('setting', key, '3', -8)
        finally:
            os.close(descriptor)
    assert review('list') == {'proposals':[{'id':setting,'kind':'setting','target':key}]}
    assert review('list',session='other')['proposals'] == []
    review('show',setting,session='other',failure=-4)
    review('show',setting,workspace=root,failure=-4)
    item=review('show',setting)
    assert (item['before'],item['after'],item['stale'])==('1','2',False)
    assert re.fullmatch('[a-f0-9]{64}',item['token'])
    review('apply',setting,'0'*64,failure=-9)
    assert file.read_bytes()==original
    def approve():
        return subprocess.run([cog,'proposal','--settings-dir',str(settings),'--workspace',str(ws),
                               '--session','first','apply',setting,item['token']],capture_output=True,text=True)
    with ThreadPoolExecutor(2) as pool:
        approvals=[pool.submit(approve) for _ in range(2)]
    assert sorted(job.result().returncode for job in approvals)==[0,1]
    assert json.loads(file.read_text())['profiles']['dev']['limits']['max-retries']==2
    stage('setting',key,'invalid',-1)
    stage('setting','providers.lab.credential-ref','untrusted',-16)
    stage('setting','defaults.tool-policy','allow',-16)
    stale=stage('setting',key,'3')
    token=review('show',stale)['token']
    file.write_text(file.read_text()+'\n')
    assert review('show',stale)['stale']
    review('apply',stale,token,failure=-9)
    assert review('reject',stale,token)['status']=='rejected'
    review('show',stale,failure=-4)

    name='example'
    skill='---\nname: example\ndescription: Test skill\n---\n\nRead the release notes.\n'
    target=ws/'.agents'/'skills'/name/'SKILL.md'
    sid=stage('skill',name,skill)
    assert not target.parent.exists()
    shown=review('show',sid)
    assert shown['before'] is None and shown['after']==skill
    assert review('apply',sid,shown['token'])['status']=='applied'
    assert target.read_text()==skill
    stage('skill',name,'---\nname: incorrect\ndescription: Wrong\n---\nbody\n',-15)
    stage('skill','../outside',skill,-16)
    stage('role','../outside','body',-16)
    stage('role',name,'---\nunterminated\n',-15)
    stage('role',name,'a'*65537,-17)
    role=stage('role',name,'Review the release notes.\n')
    assert not (settings/'agents').exists()
    reviewed=review('show',role)
    review('apply',role,reviewed['token'])
    assert (settings/'agents'/'example.md').read_text()==reviewed['after']
    assert reviewed['source']=='agents/example.md'
    # Supported role files follow the live registration, including the flat layout.
    roleconfig=json.loads(file.read_text())
    roleconfig['agents']={'example':{'description':'Role','instructions':'example.md'}}
    file.write_text(json.dumps(roleconfig))
    flat=settings/'example.md'
    flat.write_text('Before.\n'); flat.chmod(0o640)
    update=stage('role',name,'After.\n')
    flat_review=review('show',update)
    assert flat_review['before']=='Before.\n' and flat_review['source']=='example.md'
    review('apply',update,flat_review['token'])
    assert flat.read_text()=='After.\n' and flat.stat().st_mode & 0o777==0o640
    update=stage('role',name,'Newest.\n')
    flat_review=review('show',update)
    roleconfig['agents']['example']['instructions']='agents/example.md'
    file.write_text(json.dumps(roleconfig))
    assert review('show',update)['stale']
    review('apply',update,flat_review['token'],failure=-9)
    review('reject',update,flat_review['token'])
    roleconfig['agents']['example']['instructions']='other/example.md'
    file.write_text(json.dumps(roleconfig))
    stage('role',name,'Cannot silently choose a different path.',-16)

    # Interrupt an operator after it has durably claimed this approval but
    # before it can acquire the source lock. A second application must never
    # replay it, including after the target becomes the proposed value.
    interrupted=stage('skill',name,skill+'Reviewed change.\n')
    original_token=review('show',interrupted)['token']
    held=proposal_dir/('.publishing-'+interrupted)
    parent=os.open(target.parent,os.O_RDONLY|os.O_DIRECTORY)
    try:
        fcntl.flock(parent,fcntl.LOCK_EX)
        with subprocess.Popen([cog,'proposal','--settings-dir',str(settings),'--workspace',str(ws),
                               '--session','first','apply',interrupted,original_token],
                              stdout=subprocess.DEVNULL) as proc:
            try:
                end=time.monotonic()+5
                while not held.exists():
                    assert time.monotonic()<end and proc.poll() is None
                    time.sleep(.01)
            finally:
                proc.kill()
    finally:
        os.close(parent)
    assert review('list')['proposals']==[{'id':interrupted,'kind':'skill','target':name,'state':'indeterminate'}]
    assert review('list',session='other')['proposals']==[]
    review('show',interrupted,session='other',failure=-4)
    recovery=review('show',interrupted)
    assert recovery['state']=='indeterminate' and recovery['current_available']
    assert recovery['current']==recovery['before']==target.read_text()==skill
    assert recovery['token']!=original_token
    review('apply',interrupted,recovery['token'],failure=-18)
    review('reject',interrupted,original_token,failure=-9)
    # Held records use the same bounded capacity as pending records.
    copies=[]
    content=json.loads(held.read_text())
    for serial in range(127):
        rid=f'{serial:032x}'
        path=proposal_dir/('.publishing-'+rid)
        path.write_text(json.dumps({**content,'id':rid})); path.chmod(0o600)
        copies.append(path)
    stage('skill',name,skill+'Another edit.\n',-17)
    assert len(review('list')['proposals'])==128
    for path in copies:
        path.unlink()
    target.write_text(recovery['after'])
    review('reject',interrupted,recovery['token'],failure=-9)
    recovery=review('show',interrupted)
    assert recovery['current']==recovery['after']
    review('apply',interrupted,recovery['token'],failure=-18)
    assert review('reject',interrupted,recovery['token'])['status']=='dismissed'
    assert target.read_text()==recovery['after'] and review('list')['proposals']==[]
    target.write_text(skill)

    # A Workbench Files save that wins the parent lock stays intact.
    race=stage('skill',name,skill+'Old change.\n')
    race_token=review('show',race)['token']
    parent=os.open(target.parent,os.O_RDONLY|os.O_DIRECTORY)
    try:
        fcntl.flock(parent,fcntl.LOCK_EX)
        proc=subprocess.Popen([cog,'proposal','--settings-dir',str(settings),'--workspace',str(ws),
                               '--session','first','apply',race,race_token],stdout=subprocess.PIPE,text=True)
        end=time.monotonic()+5
        while not (proposal_dir/('.publishing-'+race)).exists():
            assert time.monotonic()<end and proc.poll() is None
            time.sleep(.01)
        target.write_text(skill+'Concurrent edit.\n')
    finally:
        os.close(parent)
    out,_=proc.communicate(timeout=5)
    assert proc.returncode and json.loads(out)['code']==-9
    assert target.read_text().endswith('Concurrent edit.\n')
    review('reject',race,race_token)
    target.write_text(skill)
    change=stage('skill',name,skill+'Line two.\n')
    proposed=review('show',change)
    target.rename(target.with_suffix('.previous')); target.write_text(skill)
    assert review('show',change)['stale']
    review('apply',change,proposed['token'],failure=-9)
    target.unlink(); target.symlink_to(file)
    assert review('show',change)['stale']
    review('apply',change,proposed['token'],failure=-16)
    review('reject',change,proposed['token'])
    stage('skill',name,skill,-16)
    target.unlink(); os.link(file,target)
    stage('skill',name,skill,-16)
    target.unlink()
    (ws/'.agents').rename(ws/'.original'); (ws/'.agents').symlink_to(settings,target_is_directory=True)
    stage('skill',name,skill,-16)
    assert not (settings/'skills').exists()
    assert review('list')['proposals']==[]
print('Scoped proposals, real editor commit, parser checks, stale decisions, review identity and no-follow paths passed.')
