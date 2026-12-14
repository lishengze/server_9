#!/usr/bin/env python3
"""从本工作树协议声明生成字段访问白名单；不改或复制供应商实现。"""
import argparse
import pathlib
import re


def declarations(path, flavor):
    text = pathlib.Path(path).read_text(encoding='utf-8-sig')
    regex = r'(?:class(?: EXPORT_MACRO_DEFINE)?|struct)\s+(\w+)(?:\s*:\s*public\s+([\w:]+))?\s*\{(.*?)^\s*};'
    result = {}
    for name, base, body in re.findall(regex, text, re.S | re.M):
        # 字段均在声明首段；函数体及常量不作为数据字段。
        if flavor == 'fte': body_fields = body.split('void reset')[0]
        else: body_fields = body
        fields = []
        for line in body_fields.splitlines():
            line = line.split('//')[0].strip()
            m = re.fullmatch(r'([\w:]+(?:<[^;]+>)?)\s+(\w+)(\[[^]]*\])?\s*;', line)
            if m and not m[1].startswith(('return','typedef','static')):
                if m[3] in ('[0]', '[]'): continue
                fields.append((m[1], m[2]))
        if fields or name.startswith('AgwMsg'):
            result[name] = (base, fields, body)
    return result, text


def generate(root, out):
    root = pathlib.Path(root); out = pathlib.Path(out); out.mkdir(parents=True, exist_ok=True)
    groups = [('c98', 'atp::gw::', root/'api/counter98/messages_agw_external.h'),
              ('fte','gw_message::',root/'api/src/gw_head.h'),
              ('g1','',root/'include/g1trademsg.h'),
              ('api','lb_api::',root/'api/include/order_trade_type.h')]
    import hashlib,json
    paths=[]
    for sub in ['api/src','api/include','api/counter98']:
        paths.extend(p for p in (root/sub).rglob('*') if p.suffix in ['.h','.cpp'])
    paths.extend([root/'include/g1msghead.h',root/'include/g1trademsg.h'])
    (out/'source-manifest.json').write_text(json.dumps({str(p.relative_to(root)):hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted(paths)},indent=2)+'\n')
    wanted_ids={0,3,4,5,6,800005,800006,100101,100201,101301,101401,101901,1021011,190001,290001,
                210115,210215,211915,212115,100401,100601,210415,210615,
                300001,300002,300003,300004,310001,310002,310003,310004,
                7300714,7400714,7301735,7401735,7390701,7490701,7390724,7490724,7390700,7490700,7390710,7490710}
    for flavor, ns, path in groups:
        classes, source = declarations(path,flavor)
        if flavor=='c98':
            wanted_names=['AgwMsg'+x for x in ['Login','Logout','HeartBeat','Sync','SyncFinish','CustLoginReq','CustLoginResp',
                'CashAuctionOrder','RepoAuctionOrder','IssueOrder','RightsIssueOrder','PledgeInOrOutOrder','ETFRedemptionOrder','CreditAuctionOrder','MarginTradingOrder',
                'OrderStatusAck','CancelOrder','CashAuctionTradeER','RepoAuctionTradeER','PledgeInOrOutTradeER','ETFRedemptionTradeER','CreditAuctionTradeER','MarginTradingTradeER']]
            constants={k:int(v) for k,v in re.findall(r'const MsgTypeNo_def (\w+) = (\d+);',source)}
            messages={}
            for name,(_,_,body) in classes.items():
                m=re.search(r'GetTypeID\(\) const\s*\{\s*return (\w+);',body)
                if m and (constants.get(m[1]) in wanted_ids or name in wanted_names):messages[constants[m[1]]]=name
            selected=set(messages.values())|set(wanted_names)
        else: selected=set(classes)
        def add(name):
            if name not in classes: return
            parent,fields,_=classes[name]
            dependencies=([parent] if parent in classes else [])+[m.group(1) for t,_ in fields if (m:=re.search(r'std::vector<(\w+)>',t))]
            for dep in dependencies:
                if dep not in selected:selected.add(dep);add(dep)
        for name in list(selected):add(name)
        selected=sorted(selected)
        lines=['// Generated from current protocol headers. Do not edit.']
        if flavor=='c98':
            implementation=(root/'api/counter98/messages_agw_external_nonjson.cpp').read_text(encoding='utf-8-sig')
            for name in selected:
                pattern=rf'error_code {name}::Encode\(MessageEncoder& encoder\) const\s*\{{(.*?)^\}}'
                body=re.search(pattern,implementation,re.S|re.M)
                if not body: raise ValueError('missing Encode '+name)
                prefix='encoder.PushField(len);' in body[1]
                lines.append(f'inline bool group_length(const {ns}{name}&) {{ return {str(prefix).lower()}; }}')
        for name in selected:
            if name not in classes: raise ValueError('missing class '+name)
            for const in ('','const '):lines.append(f'template<class F> void visit_fields({const}{ns}{name}& v, F&& f);')
        for name in selected:
            parent,fields,_=classes[name]
            for const in ('','const '):
                lines.append(f'template<class F> void visit_fields({const}{ns}{name}& v, F&& f) {{')
                if parent in classes:lines.append(f'    visit_fields(static_cast<{const}{ns}{parent}&>(v), f);')
                for _,field in fields:
                    if flavor=='fte':
                        # FTE structs use byte packing: references to integer members can be misaligned.
                        lines.append(f'    {{ decltype(v.{field}) value; std::memcpy(&value, &v.{field}, sizeof(value)); f("{field}", value);')
                        if not const: lines.append(f'      std::memcpy(&v.{field}, &value, sizeof(value));')
                        lines.append('    }')
                    else: lines.append(f'    f("{field}", v.{field});')
                lines.append('}')
        (out/(flavor+'_fields.inc')).write_text('\n'.join(lines)+'\n')
        if flavor=='c98':
            (out/'c98_dispatch.inc').write_text('\n'.join(f'case {i}: return C98_ACTION(atp::gw::{name});' for i,name in sorted(messages.items()))+'\n')
            (out/'c98_messages.json').write_text(__import__('json').dumps(messages,indent=2))
        print(flavor,len(selected),'types')

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--root',required=True);p.add_argument('--out',required=True);args=p.parse_args();generate(args.root,args.out)
