"""Generate explicit example fixtures and rules; no trading logic runs in the server."""
import copy
import json
from pathlib import Path
ROOT = Path(__file__).resolve().parents[1]
def ref(path): return {"from": path}
def send(name, **kw): return {"action": "send", "template": name, **kw}
def rule(name, proto, mid, steps, **kw):
    return dict(id=name, match={"meta.kind":"message","meta.protocol":proto,"meta.message":mid}, steps=steps, **kw)
def fixture(i):
    return dict(group="g1",id=f"c{i}",fields=dict(fund_account_id=f"F{i:03d}",cust_id=f"C{i:03d}",branch_id="B001",account_id=f"A{i:03d}",password="test",board_no=1,user_id=i,session_id=100+i))
def base(pair="gewei", customers=1, direct=False):
    roles=["c98","gewei"] if pair=="gewei" else ["c98","fpga_gw_primary","fpga_gw_backup"]+(["fpga_core"] if direct else [])
    c=dict(schema_version=1,pair="98+"+pair,limits={"deadline_ms":20000},endpoints=[dict(group="g1",id=r,role=r,port=0) for r in roles],clients=[fixture(i) for i in range(1,customers+1)],templates={},rules=[])
    def tmpl(name,proto,mid,fields): c["templates"][name]=dict(protocol=proto,message=mid,fields=fields)
    ident={k:ref("client."+k) for k in ["fund_account_id","cust_id","branch_id","account_id"]}
    tmpl("agw_ok","98",3,{"heart_bt_int":5})
    tmpl("account_ok","98",800006,dict(cust_id=ref("client.cust_id"),client_seq_id=ref("request.client_seq_id"),fund_account_array=[dict(fund_account_id=ref("client.fund_account_id"),branch_id=ref("client.branch_id"),account_array=[dict(account_id=ref("client.account_id"),market_id=101)])]))
    c["rules"] += [rule("agw","98",3,[send("agw_ok")],scope="group",min_hits=1),rule("sync","98",5,[{"action":"replay"}],scope="group",min_hits=1),rule("account","98",800005,[send("account_ok")],min_hits=customers)]
    tmpl("98_heartbeat","98",0,{})
    c["rules"].append(rule("98_heartbeat","98",0,[send("98_heartbeat")],scope="group"))
    if pair=="gewei":
        tmpl("fast_ok",pair,2001,dict(**ident,client_seq_id=ref("request.client_seq_id"),agw_seq_id=0,error_code=0))
        tmpl("fast_heartbeat",pair,3,{})
        c["rules"] += [rule("fast_login",pair,1001,[send("fast_ok")],min_hits=customers),rule("fast_heartbeat",pair,3,[send("fast_heartbeat")],scope="group")]
    else:
        fields={k:ref("client."+k) for k in ["fund_account_id","cust_id","branch_id","board_no","user_id","session_id"]}
        fields.update(cust_req_no=ref("request.cust_req_no"),log_type=ref("request.log_type"),holder_acc=ref("client.account_id"),trade_ip="127.0.0.1",trade_port=ref("endpoints.g1.fpga_core.port") if direct else 0,err_code=0)
        tmpl("fast_ok",pair,2006,fields)
        tmpl("fast_heartbeat",pair,2004,{})
        tmpl("securities",pair,2005,dict(head=dict(total_num=1,cur_num=1),items=[dict(security_id="600000",market_type=101,sec_index=1,buy_qty_unit=100,sell_qty_unit=100,price_unit=100)]))
        c["rules"] += [rule("fast_login",pair,1005,[send("fast_ok")],min_hits=customers),rule("fast_heartbeat",pair,1003,[send("fast_heartbeat")],scope="group"),rule("securities",pair,1004,[send("securities")],scope="group",min_hits=1)]
    return c
def call(operation,args=None,id=None,**kw):
    c=dict(group="g1",operation=operation,id=id or operation,**kw)
    if args is not None:c["args"]=args
    return dict(action="call",command=c)
def wait(typ,**fields):return dict(action="wait",match={"type":typ,**fields})
def login_steps(env):
    steps=[call("start"),wait("call_end",operation="start",result=0)]
    for f in env["clients"]:
        args={k:v for k,v in f["fields"].items() if k in ["fund_account_id","cust_id","branch_id","account_id","password"]}
        args["client_req_no"]=101
        steps += [call("login",args,id=f["id"]),wait("call_end",id=f["id"],result=0),wait("login",**{"fields.fund_account_id":args["fund_account_id"],"fields.err_code":0})]
    if env["pair"]=="98+fpga":steps += [wait("event",**{"fields.event_type":2,"fields.err_code":0})]
    return steps
def finish():return [dict(action="wait_server",match={"pending_required":0}),dict(action="finish")]
def write(name,env,steps,api=None):
    value=dict(name=name,deadline_ms=25000,environment=env,api=api or {"g1":{"need_multi_cust":int(len(env['clients'])>1 or (env['pair']=='98+fpga' and not any(x['role']=='fpga_core' for x in env['endpoints']))) }},steps=steps)
    (ROOT/"config/cases"/(name+".json")).write_text(json.dumps(value,ensure_ascii=False,indent=2)+"\n")
def main():
    for name,pair,n,direct in [("gewei_login","gewei",1,False),("gewei_multi","gewei",2,False),("fpga_gateway_multi","fpga",2,False),("fpga_direct","fpga",1,True)]:
        env=base(pair,n,direct);write(name,env,login_steps(env)+finish())
    for stage in ["account","fast"]:
        env=base();template=env["templates"]["account_ok" if stage=="account" else "fast_ok"]["fields"]
        if stage=="account":template.update(key_error_code="MOCK",key_error_msg="configured rejection",permisson_error_code=123);env["rules"][4]["min_hits"]=0
        else:template["error_code"]=123
        args={k:v for k,v in fixture(1)["fields"].items() if k in ["fund_account_id","cust_id","branch_id","account_id","password"]};args["client_req_no"]=101
        steps=[call("start"),wait("call_end",operation="start",result=0),call("login",args),wait("call_end",operation="login",result=0),wait("login",**{"fields.fund_account_id":"F001","fields.err_code":123})]+finish()
        write("gewei_"+stage+"_reject",env,steps)
if __name__=="__main__":main()

def trading(env, units=10000):
    pair=env['pair'].split('+')[1]
    ids={k:ref('client.'+k) for k in ['fund_account_id','cust_id','branch_id','account_id']}
    if pair=='gewei':
        fields=dict(**ids,client_seq_id=ref('request.client_seq_id'),order_id=ref('vars.order_sys_no_text'),clordno=ref('vars.order_sys_no'),security_id=ref('request.security_id'),market_id=101,side=ref('request.side'),ord_type=ref('request.order_type'),price=ref('request.order_price'),order_qty=ref('request.order_qty'),ord_status=1)
        order_mid,trade_mid,cancel_mid,request_mid,cancel_request=2003,2005,2004,1003,1004
        cancelfields={**fields,'client_seq_id':ref('event.client_seq_id'),'ord_status':5,'orig_clordno':ref('vars.order_sys_no')}
        fills=[dict(exec_type='F',last_qty=q,cum_qty=c,leaves_qty=10000-c,ord_status=3 if c==10000 else 2,exec_id=str(i),last_px=123400) for i,(q,c) in enumerate([(2000,2000),(3000,5000),(5000,10000)],1)]
        cancel_match={'meta.kind':'message','meta.message':cancel_request,'event.orig_clordno':ref('vars.order_sys_no'),'event.orig_client_seq_id':ref('request.client_seq_id')}
    else:
        fields={k:ref('client.'+k) for k in ['board_no','user_id']}
        fields.update(cust_req_no=ref('request.cust_req_no'),order_sys_no=ref('vars.order_sys_no'),security_id=ref('request.security_id'),order_qty=ref('request.order_qty'),order_price=ref('request.order_price'),side=ref('request.side'),order_type=ref('request.order_type'),order_status=0,sec_index=1)
        order_mid,trade_mid,cancel_mid,request_mid,cancel_request=2001,2002,2003,1001,1002
        cancelfields={k:ref('client.'+k) for k in ['board_no','user_id']}
        cancelfields.update(cust_req_no=ref('event.cust_req_no'),org_cust_req_no=ref('request.cust_req_no'),order_sys_no=ref('vars.order_sys_no'))
        fills=[dict(exec_qty=q,trade_qty=c,order_status=2 if c==100 else 1,exec_id=str(i),exec_price=123400) for i,(q,c) in enumerate([(20,20),(30,50),(50,100)],1)]
        cancel_match={'meta.kind':'message','meta.message':cancel_request,'event.order_sys_no':ref('vars.order_sys_no'),'event.org_cust_req_no':ref('request.cust_req_no')}
    env['templates']['order']=dict(protocol=pair,message=order_mid,fields=fields)
    env['templates']['cancel']=dict(protocol=pair,message=cancel_mid,fields=cancelfields)
    for f in fills:
        for k in ['last_qty','cum_qty','leaves_qty','exec_qty','trade_qty']:
            if k in f:f[k]=f[k]*units//10000
    for i,f in enumerate(fills,1):env['templates'][f'fill{i}']=dict(protocol=pair,message=trade_mid,fields={**fields,**f})
    next_steps=[]
    for i in range(3,0,-1):
        next_steps=[dict(action='select',branches=[dict(match=cancel_match,steps=[send('cancel'),dict(action='end')]),dict(after_ms=100,steps=[send(f'fill{i}')]+next_steps)])]
    env['rules'].append(rule('order_flow',pair,request_mid,[send('order')]+next_steps,min_hits=1))
    env['rules'][-1]['match']['request.qty_api100']=units
    return env

def extra_examples():
    for pair in ['gewei','fpga']:
        for cancel in [False,True]:
            env=trading(base(pair));steps=login_steps(env)
            args=dict(fund_account_id='F001',branch_id='B001',side='1',order_type='2',market_type=101,security_id='600000',order_price=123400,order_qty=10000,client_seq_id=201)
            steps += [call('order_insert',args),wait('call_end',operation='order_insert',result=0),dict(action='wait',match={'type':'order','fields.client_seq_id':201},capture='order'),wait('trade',**{'fields.exec_qty':2000,**({'fields.order_status':1} if pair=='fpga' else {})})]
            if cancel:
                args=dict(fund_account_id='F001',branch_id='B001',client_seq_id=201,client_req_no=202,order_sys_no=ref('vars.order.fields.order_sys_no'))
                steps += [call('order_cancel',args),wait('call_end',operation='order_cancel',result=0),wait('cancel'),dict(action='absent',match={'type':'trade'},timeout_ms=400)]
            else:steps += [wait('trade',**{'fields.exec_qty':3000,**({'fields.order_status':1} if pair=='fpga' else {})}),wait('trade',**{'fields.exec_qty':5000,**({'fields.order_status':2} if pair=='fpga' else {})})]
            write(pair+('_partial_cancel_api_units' if cancel else '_three_fills_api_units'),env,steps+finish())
    env=base('gewei',2)
    normal=login_steps(env)
    # Gate first AGW reply while both API calls have begun (A07).
    env['rules'][0]['steps']=[dict(action='await',match={'meta.kind':'gate','event.name':'release_agw'},timeout_ms=5000),send('agw_ok')]
    calls=[normal[2]['command'],normal[5]['command']]
    steps=normal[:2]+[call('parallel_login',calls=calls),wait('call_begin',operation='login',count=2)]
    # count is a step attribute, not part of the callback predicate.
    steps[-1]['match'].pop('count');steps[-1]['count']=2
    steps += [dict(action='wait_server',match={'hits.agw':1}),dict(action='absent',match={'type':'call_end','operation':'login'},timeout_ms=50),dict(action='gate',name='release_agw',scope={'group_id':'g1'}),dict(action='wait',match={'type':'call_end','operation':'login','result':0},count=2),dict(action='wait',match={'type':'login','fields.err_code':0},count=2)]+finish()
    write('gewei_concurrent_login',env,steps)
if __name__=='__main__':extra_examples()

def query_examples():
    env=base();steps=login_steps(env)
    operations=[('order_query',300002,310002),('order_batch_query',300002,310002),('trade_query',300003,310003),('trade_batch_query',300003,310003),('fund_query',300004,310004),('position_query',7300714,7400714),('max_order_qty_query',300001,310001),('total_fund_asset_query',7301735,7401735),('fund_maxdraw_query',7390701,7490701),('cust_margin_avl_query',7390724,7490724),('asset_debts_query',7390700,7490700),('credit_max_order_qty_query',7390710,7490710)]
    for i,(op,req,rsp) in enumerate(operations,501):
        name='query_'+str(req)
        if name not in env['templates']:
            fields={k:ref('client.'+k) for k in ['fund_account_id','cust_id','branch_id']};fields['client_seq_id']=ref('request.client_seq_id')
            # Empty repeat groups use protocol defaults; scalar amounts are configured literals.
            if rsp==310004:fields.update(available_t0=123450000,leaves_value=90000000)
            env['templates'][name]=dict(protocol='98',message=rsp,fields=fields)
            env['rules'].append(rule(name,'98',req,[send(name)],min_hits=1))
        callback={'order_batch_query':'order_query','trade_batch_query':'trade_query'}.get(op,op)
        args=dict(fund_account_id='F001',branch_id='B001',client_req_no=i)
        steps += [call(op,args,id=str(i)),wait('call_end',id=str(i),result=0)]
        arrays={'order_query','trade_query','position_query','total_fund_asset_query','fund_maxdraw_query'}
        expected={'ctl.client_req_no' if callback in arrays else 'fields.client_req_no':i}
        if callback in arrays:expected.update({'ctl.count':0,'ctl.is_last':1})
        if callback=='fund_query':expected['fields.avail_amount']=123450000
        steps += [wait(callback,**expected)]
    write('queries_12',env,steps+finish())
    env=trading(base(),1000000);steps=login_steps(env)
    args=dict(fund_account_id='F001',branch_id='B001',side='1',order_type='2',market_type=101,security_id='600000',order_price=123400,order_qty=1000000,client_seq_id=201)
    steps += [call('order_insert',args),wait('call_end',operation='order_insert',result=0),wait('order'),wait('trade',**{'fields.exec_qty':200000}),wait('trade',**{'fields.exec_qty':300000}),wait('trade',**{'fields.exec_qty':500000})]
    write('gewei_10000_shares',env,steps+finish())
if __name__=='__main__':query_examples()

def orders98(env):
    fields={k:ref('client.'+k) for k in ['fund_account_id','cust_id','branch_id','account_id']}
    fields.update(client_seq_id=ref('request.client_seq_id'),client_order_no=ref('vars.order_sys_no'),order_id=ref('vars.order_sys_no_text'),security_id=ref('request.security_id'),market_id=ref('request.market_id'),business_type=ref('request.business_type'),side=ref('request.side'),ord_type=ref('request.order_type'),price=ref('request.price'),order_qty=ref('request.order_qty'),leaves_qty=ref('request.order_qty'),cum_qty=0,order_status=0)
    env['templates']['98_ack']=dict(protocol='98',message=290001,fields=fields)
    for mid in [100101,100201,101301,101401,101901,101201,7100701,7101701]:env['rules'].append(rule('order98_'+str(mid),'98',mid,[send('98_ack',retain=True)]))
    cancel={k:ref('client.'+k) for k in ['fund_account_id','cust_id','branch_id','account_id']}
    cancel.update(client_seq_id=ref('request.client_seq_id'),orig_cli_ord_no=ref('request.orig_cli_ord_no'))
    env['templates']['98_cancel']=dict(protocol='98',message=190001,fields=cancel)
    env['rules'].append(rule('cancel98','98',190001,[send('98_cancel',retain=True)]))
    return env

def server_examples():
    queries=json.loads((ROOT/'config/cases/queries_12.json').read_text())['environment']
    for name,pair,direct in [('98-gewei','gewei',False),('98-fpga-gateway','fpga',False),('98-fpga-direct','fpga',True)]:
        env=orders98(trading(base(pair,1,direct)))
        env['templates'].update({k:v for k,v in queries['templates'].items() if k.startswith('query_')})
        env['rules'] += [dict(r,min_hits=0) for r in queries['rules'] if r['id'].startswith('query_')]
        for i,p in enumerate(env['endpoints']):p['port']=19098+i
        for r in env['rules']:r['min_hits']=0
        env['limits']['deadline_ms']=60000
        (ROOT/'config'/(name+'.json')).write_text(json.dumps(env,ensure_ascii=False,indent=2)+'\n')
    env=base('fpga');env['templates']['fast_ok']['fields']['err_code']=456
    steps=login_steps(env)[:-1];steps[-1]['match']['fields.err_code']=456
    for r in env['rules']:
        if r['id']=='securities':r['min_hits']=0
    write('fpga_login_reject',env,steps+finish())
    env=trading(base('fpga'));env['limits']['deadline_ms']=60000
    env['rules'].append(dict(id='primary_outage',scope='group',match={'meta.kind':'gate','event.name':'drop_primary'},steps=[dict(action='outage',endpoint='fpga_gw_primary',duration_ms=30000)]))
    steps=login_steps(env)+[dict(action='gate',name='drop_primary',scope={'group_id':'g1'}),dict(action='wait_log',group='g1',role='fpga_gw_primary',result='error',min_count=3,timeout_ms=15000,after_shutdown=True),dict(action='wait_server',match={'endpoints.g1.fpga_gw_backup.connections':1},timeout_ms=30000)]
    args=dict(fund_account_id='F001',branch_id='B001',side='1',order_type='2',market_type=101,security_id='600000',order_price=123400,order_qty=10000,client_seq_id=201)
    steps += [call('order_insert',args),wait('call_end',operation='order_insert',result=0),wait('order'),dict(action='wait',match={'type':'trade'},count=3),dict(action='wait_server',match={'pending_required':0},timeout_ms=25000),dict(action='finish')]
    write('fpga_failover',env,steps,api={'g1':{'need_multi_cust':1}})
    path=ROOT/'config/cases/fpga_failover.json';case=json.loads(path.read_text());case['deadline_ms']=65000;path.write_text(json.dumps(case,indent=2)+'\n')
if __name__=='__main__':server_examples()
