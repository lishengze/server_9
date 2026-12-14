"""Control failures and process-supervisor deadlines must produce failure evidence."""
import importlib.util,json,os,pathlib,subprocess,time,signal
ROOT=pathlib.Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('network',ROOT/'tests/network_test.py');n=importlib.util.module_from_spec(spec);spec.loader.exec_module(n)

def raw_case(config,name,command=None,close_control=False):
    directory=n.BUILD/'boundary-tests'/name;directory.mkdir(parents=True,exist_ok=True)
    path=directory/'config.json';path.write_text(json.dumps(config));r,w=os.pipe();rr,ww=os.pipe();buffer=[b'']
    p=subprocess.Popen([str(n.BUILD/'mock_server'),'--config',str(path),'--run-id',name,'--output',str(directory),'--control-read',str(r),'--control-write',str(ww)],pass_fds=(r,ww));os.close(r);os.close(ww)
    try:
        ready=n.control_read(rr,buffer);assert ready['type']=='ready',ready
        if command:os.write(w,(json.dumps(command)+'\n').encode())
        if close_control:os.close(w);w=-1
        while True:
            message=n.control_read(rr,buffer)
            if message['type']=='summary':break
        assert message['outcome']!=0,message
        assert p.wait(timeout=3)!=0
        assert json.loads((directory/'summary.json').read_text())['outcome']!=0
    finally:
        if w>=0:os.close(w)
        os.close(rr)
        if p.poll() is None:p.kill();p.wait()

def main():
    import argparse
    parser=argparse.ArgumentParser();parser.add_argument('--build',required=True);n.BUILD=pathlib.Path(parser.parse_args().build).resolve()
    for name,extra in [('wrong_sequence',dict(seq=2)),('wrong_run',dict(run_id='other')),('unknown_gate',dict(type='gate',name='not_waiting',scope={'group_id':'g1'}))]:
        command=dict(v=1,run_id=name,type='inspect',seq=1);command.update(extra);raw_case(n.examples.base(),name,command)
    raw_case(n.examples.base(),'control_eof',close_control=True)
    config=n.examples.base();config['limits']['deadline_ms']=100;raw_case(config,'server_deadline')
    # A genuine API start is attempted, but this test only checks the outer watchdog.
    # Its impossible callback expectation is deliberately not an API acceptance assertion.
    case=json.loads((ROOT/'config/cases/gewei_login.json').read_text());case['deadline_ms']=1000;case['steps'][1]['timeout_ms']=10000
    directory=n.BUILD/'boundary-tests';casepath=directory/'watchdog.json';casepath.write_text(json.dumps(case))
    output=directory/('watchdog-run-'+str(os.getpid()));started=time.monotonic()
    p=subprocess.Popen([str(n.BUILD/'mock_check'),'--case',str(casepath),'--output',str(output)],stdout=subprocess.PIPE,stderr=subprocess.PIPE)
    worker=None;server_pid=None
    try:
        until=time.monotonic()+.8
        while time.monotonic()<until:
            children=pathlib.Path(f'/proc/{p.pid}/task/{p.pid}/children').read_text().split()
            if children:
                worker=int(children[0]);child_file=pathlib.Path(f'/proc/{worker}/task/{worker}/children')
                grandchildren=child_file.read_text().split() if child_file.exists() else []
                if grandchildren:server_pid=int(grandchildren[0]);break
            time.sleep(.005)
        assert worker and server_pid,'worker/server did not start'
        os.kill(worker,signal.SIGSTOP)  # Force an unresponsive worker without altering the API.
        stdout,stderr=p.communicate(timeout=5)
        assert p.returncode!=0 and time.monotonic()-started<4,stdout
        assert not pathlib.Path(f'/proc/{worker}').exists(),'worker not reaped'
        assert not pathlib.Path(f'/proc/{server_pid}').exists(),'server not reaped'
    finally:
        if p.poll() is None:
            if worker:os.killpg(worker,signal.SIGKILL)
            p.kill();p.wait()
    result=json.loads((output/'result.json').read_text());assert result['reason']=='outer process deadline exceeded',result
    observation=dict(name='observe_only',mode='observe',deadline_ms=2000,environment=n.examples.base(),steps=[dict(action='inspect',match={'hits.agw':0}),dict(action='finish')])
    for r in observation['environment']['rules']:r['min_hits']=0
    path=directory/'observation.json';path.write_text(json.dumps(observation));output=directory/('observation-run-'+str(os.getpid()))
    observed=subprocess.run([str(n.BUILD/'mock_check'),'--case',str(path),'--output',str(output)],capture_output=True,timeout=5)
    assert observed.returncode==3,observed.stderr
    assert json.loads((output/'result.json').read_text())['status']=='observed'
    observation['mode']='assert';path.write_text(json.dumps(observation));output=directory/('no-api-run-'+str(os.getpid()))
    assert subprocess.run([str(n.BUILD/'mock_check'),'--case',str(path),'--output',str(output)],capture_output=True,timeout=5).returncode!=0,'no API call falsely passed'
    print('PASS rejected control envelopes, unmatched gate, EOF, server deadline, outer watchdog')
if __name__=='__main__':main()
