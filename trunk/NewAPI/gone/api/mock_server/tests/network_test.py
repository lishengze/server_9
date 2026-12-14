"""Socket/control integration against mock_server; explicitly NOT an API callback test."""
import argparse, contextlib, importlib.util, json, os, pathlib, select, socket, struct, subprocess, time
ROOT=pathlib.Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('examples',ROOT/'tools/make_examples.py');examples=importlib.util.module_from_spec(spec);spec.loader.exec_module(examples)
BUILD=None

def wire(proto,mid,fields,request=False):
    cmd=[str(BUILD/'mock_wire'),proto,str(mid),'encode']+(['request'] if request else [])
    return bytes.fromhex(subprocess.check_output(cmd,input=json.dumps(fields).encode()).decode())
def decode(proto,mid,data):return json.loads(subprocess.check_output([str(BUILD/'mock_wire'),proto,str(mid),'decode'],input=data.hex().encode()))
def exact(sock,n):
    out=b''
    while len(out)<n:
        part=sock.recv(n-len(out))
        if not part:raise AssertionError('unexpected connection EOF')
        out+=part
    return out

def receive(sock,proto):
    head=exact(sock,8 if proto=='gewei' else 16)
    mid,size=struct.unpack_from('!II' if proto=='gewei' else '<II',head)
    if proto=='98':size=struct.unpack_from('<I',head,12)[0]
    frame=head+exact(sock,size+(0 if proto=='fpga' else 4))
    return mid,decode(proto,mid,frame)

def control_read(fd,buffer):
    deadline=time.monotonic()+5
    while b'\n' not in buffer[0]:
        assert time.monotonic()<deadline,'control timeout'
        if not select.select([fd],[],[],.1)[0]:continue
        part=os.read(fd,65536);assert part,'control EOF';buffer[0]+=part
    line,buffer[0]=buffer[0].split(b'\n',1)
    return json.loads(line)

@contextlib.contextmanager
def server(config,name,expect_failure=False):
    directory=BUILD/'network-tests'/name
    directory.mkdir(parents=True,exist_ok=True)
    path=directory/'config.json';path.write_text(json.dumps(config))
    r,w=os.pipe();rr,ww=os.pipe()
    process=subprocess.Popen([str(BUILD/'mock_server'),'--config',str(path),'--run-id',name,'--output',str(directory),'--control-read',str(r),'--control-write',str(ww)],pass_fds=(r,ww))
    os.close(r);os.close(ww);buffer=[b''];sequence=0;socks=[]
    try:
        ready=control_read(rr,buffer);assert ready['type']=='ready',ready
        ports={(p['group_id'],p['role']):p['port'] for p in ready['endpoints']}
        def connect(role,group='g1'):
            s=socket.create_connection(('127.0.0.1',ports[group,role]),timeout=3);socks.append(s);return s
        def command(kind,**kw):
            nonlocal sequence
            sequence+=1;os.write(w,(json.dumps(dict(v=1,run_id=name,seq=sequence,type=kind,**kw))+'\n').encode());return control_read(rr,buffer)
        yield connect,command,ports
        ack=command('finish');assert ack['type']=='ack',ack
        summary=control_read(rr,buffer);assert summary['type']=='summary',summary
        assert (summary['outcome']!=0)==expect_failure,summary
        assert (process.wait(timeout=3)!=0)==expect_failure
    finally:
        for s in socks:s.close()
        os.close(w);os.close(rr)
        if process.poll() is None:process.terminate()
        try:process.wait(timeout=3)
        except subprocess.TimeoutExpired:process.kill();process.wait()

def login(connect,pair,customers=1):
    c98=connect('c98');c98.sendall(wire('98',3,{}));assert receive(c98,'98')[0]==3
    c98.sendall(wire('98',5,{'no_parition_array':[{'partition':0,'index':-1}]}));assert receive(c98,'98')[0]==6
    fast=connect('gewei' if pair=='gewei' else 'fpga_gw_primary')
    for i in range(1,customers+1):
        client=examples.fixture(i)['fields'];request={k:client[k] for k in ['cust_id','fund_account_id','branch_id','account_id']};request['client_seq_id']=101
        c98.sendall(wire('98',800005,request,True));mid,answer=receive(c98,'98');assert mid==800006 and answer['fund_account_array'][0]['fund_account_id']==client['fund_account_id']
        if pair=='gewei':fast.sendall(wire(pair,1001,request,True));mid,answer=receive(fast,pair);assert mid==2001 and answer['fund_account_id']==client['fund_account_id']
        else:
            request.pop('account_id');request['holder_acc']=client['account_id'];request['cust_req_no']=request.pop('client_seq_id');request['log_type']=2
            fast.sendall(wire(pair,1005,request,True));mid,answer=receive(fast,pair);assert mid==2006 and answer['user_id']==i
    if pair=='fpga':fast.sendall(wire(pair,1004,{'cust_req_no':102},True));mid,answer=receive(fast,pair);assert mid==2005 and answer['items'][0]['sec_index']==1
    return c98,fast

def test_logins():
    for pair in ['gewei','fpga']:
        with server(examples.base(pair,2),pair+'_multi') as (connect,control,ports):login(connect,pair,2)

def test_trades():
    for pair in ['gewei','fpga']:
        for cancel in [False,True]:
            with server(examples.trading(examples.base(pair)),pair+('_cancel' if cancel else '_fills')) as (connect,control,ports):
                _,fast=login(connect,pair)
                if pair=='gewei':request=dict(fund_account_id='F001',cust_id='C001',branch_id='B001',account_id='A001',client_seq_id=201,order_qty=10000,order_price=123400,security_id='600000',side='1',order_type='2');mid=1003
                else:request=dict(board_no=1,user_id=1,cust_req_no=201,order_qty=100,order_price=123400,security_id='600000',side='1',order_type='2',header=dict(board_no=1,user_id=1,session_id=101));mid=1001
                fast.sendall(wire(pair,mid,request,True));_,order=receive(fast,pair);_,trade=receive(fast,pair)
                assert trade['last_qty' if pair=='gewei' else 'exec_qty']==(2000 if pair=='gewei' else 20)
                if cancel:
                    if pair=='gewei':request=dict(fund_account_id='F001',client_seq_id=202,orig_client_seq_id=201,orig_clordno=int(order['order_id']));mid=1004
                    else:request=dict(board_no=1,user_id=1,cust_req_no=202,org_cust_req_no=201,order_sys_no=order['order_sys_no']);mid=1002
                    fast.sendall(wire(pair,mid,request,True));mid,answer=receive(fast,pair);assert mid==(2004 if pair=='gewei' else 2003)
                    assert not select.select([fast],[],[],.35)[0],'cancelled fills still emitted'
                else:
                    fills=[trade,receive(fast,pair)[1],receive(fast,pair)[1]]
                    assert sum(f['last_qty' if pair=='gewei' else 'exec_qty'] for f in fills)==(10000 if pair=='gewei' else 100)
                    if pair=='fpga':
                        assert [order['session_seq_no']]+[f['session_seq_no'] for f in fills]==[1,2,3,4]
                        assert [f['order_status'] for f in fills]==[1,1,2], 'FPGA fill status dictionary'

def test_outage():
    c=examples.base('fpga')
    c['rules'].append(dict(id='outage',scope='group',match={'meta.kind':'gate','event.name':'drop_primary'},steps=[dict(action='outage',endpoint='fpga_gw_primary',duration_ms=100)]))
    with server(c,'outage') as (connect,control,ports):
        _,primary=login(connect,'fpga');ack=control('gate',name='drop_primary',scope={'group_id':'g1'});assert ack['type']=='ack',ack
        assert primary.recv(1)==b''
        try:socket.create_connection(('127.0.0.1',ports['g1','fpga_gw_primary']),timeout=.03)
        except OSError:pass
        else:raise AssertionError('stopped listener still accepts')
        backup=connect('fpga_gw_backup');backup.sendall(wire('fpga',1005,dict(fund_account_id='F001',cust_req_no=301,log_type=2),True));assert receive(backup,'fpga')[0]==2006
        end=time.monotonic()+2
        while True:
            status=control('inspect');assert status['type']=='ack',status
            if status['snapshot']['pending_required']==0:break
            assert time.monotonic()<end;time.sleep(.02)
        restored=connect('fpga_gw_primary');restored.sendall(wire('fpga',1003,{},True));assert receive(restored,'fpga')[0]==2004

def test_queries():
    case=json.loads((ROOT/'config/cases/queries_12.json').read_text())
    with server(case['environment'],'queries') as (connect,control,ports):
        c98,_=login(connect,'gewei')
        for req,rsp in [(300002,310002),(300003,310003),(300004,310004),(7300714,7400714),(300001,310001),(7301735,7401735),(7390701,7490701),(7390724,7490724),(7390700,7490700),(7390710,7490710)]:
            fields=dict(fund_account_id='F001',cust_id='C001',branch_id='B001',client_seq_id=req)
            c98.sendall(wire('98',req,fields,True));mid,answer=receive(c98,'98');assert mid==rsp and answer['client_seq_id']==req
            if req==300004:assert answer['available_t0']==123450000

def test_replay():
    c=examples.base()
    fields={k:examples.ref('client.'+k) for k in ['fund_account_id','cust_id','branch_id','account_id']}
    fields.update(client_seq_id=examples.ref('request.client_seq_id'),client_order_no=examples.ref('vars.order_sys_no'),order_id=examples.ref('vars.order_sys_no_text'))
    c['templates']['ack']=dict(protocol='98',message=290001,fields=fields)
    c['rules'].append(examples.rule('replay_order','98',100101,[examples.send('ack',retain=True),dict(action='remember',template='ack'),examples.send('ack'),dict(action='await',match={'meta.kind':'gate','event.name':'drop_98'},timeout_ms=3000),dict(action='outage',endpoint='c98',duration_ms=60),dict(action='resume_send',template='ack')],disconnect='await_98_sync',min_hits=1))
    with server(c,'replay') as (connect,control,ports):
        c98,_=login(connect,'gewei');c98.sendall(wire('98',100101,dict(fund_account_id='F001',client_seq_id=777),True));mid,ack=receive(c98,'98');assert mid==290001 and ack['index']==1
        assert not select.select([c98],[],[],.03)[0],'higher index overtook remembered record'
        reply=control('gate',name='drop_98',scope={'group_id':'g1','fixture_id':'c1'});assert reply['type']=='ack',reply
        assert c98.recv(1)==b''
        until=time.monotonic()+2
        while True:
            reply=control('inspect');assert reply['type']=='ack',reply
            if reply['snapshot']['endpoints']['g1']['c98']['enabled']:break
            assert time.monotonic()<until;time.sleep(.02)
        new=connect('c98');new.sendall(wire('98',3,{}));assert receive(new,'98')[0]==3
        new.sendall(wire('98',5,{'no_parition_array':[{'partition':1,'index':1}]}))
        assert [receive(new,'98')[1]['index'],receive(new,'98')[1]['index']]==[2,3]
        assert receive(new,'98')[0]==6
        assert receive(new,'98')[1]['index']==4

def test_98_orders():
    c=examples.orders98(examples.base())
    with server(c,'eight_98_orders') as (connect,control,ports):
        c98,_=login(connect,'gewei')
        for seq,mid in enumerate([100101,100201,101301,101401,101901,101201,7100701,7101701],1):
            fields=dict(fund_account_id='F001',client_seq_id=seq,security_id='600000',market_id=101,business_type=1,side='1',order_type='2',price=123400,order_qty=10000)
            c98.sendall(wire('98',mid,fields,True));reply,answer=receive(c98,'98');assert reply==290001 and answer['client_seq_id']==seq and answer['index']==seq
            assert answer['order_qty']==answer['leaves_qty']==10000 and answer['cum_qty']==0, 'new order must not look cancelled'
        c98.sendall(wire('98',190001,dict(fund_account_id='F001',client_seq_id=90,orig_cli_ord_no=8),True));mid,answer=receive(c98,'98');assert mid==190001 and answer['orig_cli_ord_no']==8

def test_two_groups():
    c=examples.base('fpga');second=examples.base('fpga')
    for item in second['endpoints']+second['clients']:item['group']='g2'
    c['endpoints']+=second['endpoints'];c['clients']+=second['clients']
    with server(c,'two_groups') as (connect,control,ports):
        login(connect,'fpga')
        login(lambda role:connect(role,'g2'),'fpga')
        snapshot=control('inspect')['snapshot'];assert snapshot['endpoints']['g1']['c98']['connections']==1 and snapshot['endpoints']['g2']['c98']['connections']==1

def test_accept_boundaries():
    c=examples.base();c['limits']['connections']=2
    with server(c,'exact_connection_limit') as (connect,control,ports):
        c98,fast=login(connect,'gewei')
        c98.sendall(wire('98',0,{}));assert receive(c98,'98')[0]==0
        fast.sendall(wire('gewei',3,{}));assert receive(fast,'gewei')[0]==3
    c=examples.base()
    for r in c['rules']:r['min_hits']=0
    c['rules'].append(dict(id='drop_on_accept',scope='group',max_hits=1,match={'meta.kind':'connected','meta.role':'c98'},steps=[dict(action='outage',endpoint='c98',duration_ms=50)]))
    with server(c,'outage_on_accept') as (connect,control,ports):
        first=connect('c98');assert first.recv(1)==b''
        until=time.monotonic()+2
        while True:
            reply=control('inspect');assert reply['type']=='ack',reply
            if reply['snapshot']['endpoints']['g1']['c98']['enabled']:break
            assert time.monotonic()<until;time.sleep(.01)
        restored=connect('c98');restored.sendall(wire('98',0,{}));assert receive(restored,'98')[0]==0
    c=examples.base()
    for r in c['rules']:r['min_hits']=0
    c['rules'].append(dict(id='stop_on_accept',scope='group',max_hits=1,match={'meta.kind':'connected','meta.role':'c98'},steps=[dict(action='listen',endpoint='c98',enabled=False)]))
    with server(c,'listen_off_on_accept') as (connect,control,ports):
        existing=connect('c98');existing.sendall(wire('98',0,{}));assert receive(existing,'98')[0]==0
        assert not control('inspect')['snapshot']['endpoints']['g1']['c98']['enabled']

def test_request_then_eof():
    c=examples.base()
    for r in c['rules']:r['min_hits']=0
    with server(c,'request_and_eof') as (connect,control,ports):
        peer=connect('c98');peer.sendall(wire('98',0,{}));peer.shutdown(socket.SHUT_WR)
        while peer.recv(4096):pass
        other=connect('gewei');other.sendall(wire('gewei',3,{}));assert receive(other,'gewei')[0]==3
        assert control('inspect')['snapshot']['endpoints']['g1']['gewei']['connections']==1

def test_required_frame_disconnect():
    for ended in [True,False]:
        c=examples.base()
        for r in c['rules']:r['min_hits']=0
        c['limits'].update(send_bytes=8<<20,total_send_bytes=16<<20)
        c['templates']['large']=dict(protocol='98',message=800006,fields=dict(cust_id='C001',client_seq_id=1,fund_account_array=[],key_error_msg='x'*(512<<10)))
        for r in c['rules']:
            if r['id']=='98_heartbeat':
                r['steps']=[examples.send('large') for _ in range(8)]
                if not ended:r['steps'] += [dict(action='delay',ms=5000),dict(action='end')]
        with server(c,'required_frame_'+('lost' if ended else 'cancelled'),expect_failure=ended) as (connect,control,ports):
            peer=socket.socket();peer.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,1024);peer.settimeout(3);peer.connect(('127.0.0.1',ports['g1','c98']))
            try:
                peer.sendall(wire('98',0,{}));until=time.monotonic()+2
                while True:
                    snap=control('inspect')['snapshot'];counts=snap['evidence']['counts']
                    if counts.get('queued',0)==8:break
                    assert time.monotonic()<until;time.sleep(.01)
                assert counts.get('sent',0)<8,'test did not create pending frames'
            finally:peer.close()
            until=time.monotonic()+2
            while control('inspect')['snapshot']['endpoints']['g1']['c98']['connections']:
                assert time.monotonic()<until;time.sleep(.01)

def test_cross_connection_partial_required():
    c=examples.base()
    for r in c['rules']:r['min_hits']=0
    c['limits'].update(send_bytes=8<<20,total_send_bytes=16<<20)
    c['templates']['large']=dict(protocol='98',message=800006,fields=dict(cust_id='C001',client_seq_id=1,fund_account_array=[],key_error_msg='x'*(512<<10)))
    for r in c['rules']:
        if r['id']=='fast_heartbeat':r['steps']=[examples.send('large',target='c98') for _ in range(8)]+[dict(action='delay',ms=5000),dict(action='end')]
    peer=None
    try:
        with server(c,'cross_target_partial_required',expect_failure=True) as (connect,control,ports):
            peer=socket.socket();peer.setsockopt(socket.SOL_SOCKET,socket.SO_RCVBUF,1024);peer.settimeout(3);peer.connect(('127.0.0.1',ports['g1','c98']))
            peer.sendall(wire('98',3,{}));assert receive(peer,'98')[0]==3
            origin=connect('gewei');origin.sendall(wire('gewei',3,{}))
            until=time.monotonic()+2
            while True:
                snap=control('inspect')['snapshot'];counts=snap['evidence']['counts']
                if counts.get('queued',0)==9:break
                assert time.monotonic()<until;time.sleep(.01)
            assert peer.recv(16,socket.MSG_PEEK),'target has no written prefix'
            assert counts.get('sent',0)<9,'test has no pending frames'
            origin.close()
            until=time.monotonic()+2
            while True:
                snap=control('inspect')['snapshot']
                if snap['endpoints']['g1']['gewei']['connections']==0:break
                assert time.monotonic()<until;time.sleep(.01)
            assert snap['endpoints']['g1']['c98']['connections']==1
            assert snap['pending_required']==0,'origin flow was not cancelled'
            assert snap['evidence']['counts'].get('required_lost',0)==0,'live target falsely reported lost'
            # The context sends finish now. The still-live partial frame alone
            # must make finish fail; no flow, deferred frame or lost count can mask it.
    finally:
        if peer is not None:peer.close()

def main():
    global BUILD
    parser=argparse.ArgumentParser();parser.add_argument('--build',required=True);BUILD=pathlib.Path(parser.parse_args().build).resolve()
    for test in [test_logins,test_trades,test_outage,test_queries,test_replay,test_98_orders,test_two_groups,test_accept_boundaries,test_request_then_eof,test_required_frame_disconnect,test_cross_connection_partial_required]:test();print('PASS',test.__name__,flush=True)
if __name__=='__main__':main()
