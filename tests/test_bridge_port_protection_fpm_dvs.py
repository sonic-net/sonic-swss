"""Real TCP FPM -> Redis -> orchagent -> compatible SAI protection tests.

The synthetic peer uses the shared-header encoder where specified.
The wire layout and REPLAY_DONE contract follow SONiC bridge-port protection
HLD revision 1.12, sections 8.1.3 and 11.
https://github.com/sonic-net/SONiC/blob/1754f42ca82dfe133bc6b0fa74b7b028d0565056/doc/vxlan/EVPN/BridgePort_Protection_HLD.md
"""
import socket
import struct
import pytest
from dvslib.dvs_bridge_port_protection import (
    bpp_dvs_enabled, bpp_requirements, bpp, bpp_instrumented, bpp_fpm,
    FpmSession, BINDING, OBJECTS, CONFIG, BP, NHG, NH, TUNNEL,
    GROUP_ATTR, ADMIN_ATTR, run, poll, stable, frame, binding_frame,
    member_frame, group_frame, group_esi, restart_fpmsyncd_after_sigkill,
)

pytestmark = [bpp_dvs_enabled, pytest.mark.usefixtures('bpp_requirements')]


def exact(bpp, table, key, expected):
    bpp.app_db.wait_for_field_match(table,str(key),expected)
    assert bpp.app_db.get_entry(table,str(key)) == expected


def member_row(ip, mac='02:00:00:00:00:02', kind='l3'):
    return dict(remote_vtep=ip,type=kind,family='AF_INET6' if ':' in ip else 'AF_INET',
                router_mac=mac if kind=='l3' else '')


def member_key(bpp, ip=None, kind='l3'):
    expected=member_row(ip or bpp.ip,kind=kind)
    def find():
        keys=[key for key in bpp.app_db.get_keys(OBJECTS)
              if bpp.app_db.get_entry(OBJECTS,key)==expected]
        assert len(keys)<=1, keys
        return keys[0] if keys else None
    key=poll(find)
    assert int(key)>>28==4
    return key


def group_key(bpp, wire=None, esi=None):
    identity=(group_esi(wire if wire is not None else bpp.group_id) if esi is None else esi).hex(':')
    def find():
        keys=[key for key in bpp.app_db.get_keys(OBJECTS)
              if bpp.app_db.get_entry(OBJECTS,key).get('esi')==identity]
        assert len(keys)<=1, keys
        return keys[0] if keys else None
    key=poll(find)
    assert int(key)>>28==8
    return key


def group_row(wire, members, esi=None):
    return {'esi':(group_esi(wire) if esi is None else esi).hex(':'),
            'nexthop_group':','.join(sorted(set(map(str,members)),key=int))}


def install(bpp,session,wire=None,esi=None):
    wire=bpp.group_id if wire is None else wire
    # Deliberately send Binding before Group: publication waits for resolution.
    session.send(binding_frame(session.ifindex(),wire))
    session.send(group_frame(wire,[(bpp.member_id,bpp.ip,bpp.mac)],esi=esi))
    session.send(member_frame(bpp.member_id,bpp.ip))


def assert_fpm_path(bpp, expected):
    assert bpp.state()['protection_state']==expected
    assert bpp.asic.get_entry(BP,bpp.bridge_oid())[ADMIN_ATTR]=='SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_'+expected
    assert bpp.state()['reconciliation_state']=='STEADY'


@pytest.mark.parametrize('identifier',[0x80000000,0x80000001,0x8fffffff])
@pytest.mark.parametrize('producer',['crafted','reference_cpp'])
def test_binding_uint32_add_update_duplicate_and_delete(bpp,bpp_fpm,identifier,producer):
    index=bpp_fpm.ifindex()
    bpp_fpm.send(group_frame(identifier,[(bpp.member_id,bpp.ip,bpp.mac)]))
    data=(bpp_fpm.encode('binding',index,'add',identifier) if producer=='reference_cpp'
          else binding_frame(index,identifier))
    bpp_fpm.send(data)
    key=group_key(bpp,identifier)
    exact(bpp,BINDING,bpp.po,{'nexthop_group':key})
    bpp_fpm.send(data); exact(bpp,BINDING,bpp.po,{'nexthop_group':key})
    other=0x80002001 if identifier!=0x80002001 else 0x80002002
    bpp_fpm.send(group_frame(other,[(bpp.member_id,bpp.ip,bpp.mac)]))
    bpp_fpm.send(binding_frame(index,other))
    exact(bpp,BINDING,bpp.po,{'nexthop_group':group_key(bpp,other)})
    data=(bpp_fpm.encode('binding',index,'del',0) if producer=='reference_cpp'
          else binding_frame(index,0,deleting=True))
    bpp_fpm.send(data); bpp.app_db.wait_for_deleted_entry(BINDING,bpp.po)
    bpp_fpm.send(data); bpp_fpm.barrier(); assert not bpp.app_db.get_entry(BINDING,bpp.po)


def test_legacy_l2_es_binding_passes_through_without_protection_attachment(bpp,bpp_fpm):
    bpp.policy()
    index=bpp_fpm.ifindex()
    legacy=0x20000001
    bpp_fpm.send(binding_frame(index,legacy))
    exact(bpp,BINDING,bpp.po,{'nexthop_group':str(legacy)})
    assert not bpp.app_db.get_entry(OBJECTS,str(legacy))
    assert bpp.asic.get_entry(BP,bpp.bridge_oid()).get(GROUP_ATTR) in (None,'oid:0x0')

    install(bpp,bpp_fpm)
    exact(bpp,BINDING,bpp.po,{'nexthop_group':group_key(bpp)})
    bpp.path('PRIMARY')
    bpp_fpm.send(binding_frame(index,legacy))
    exact(bpp,BINDING,bpp.po,{'nexthop_group':str(legacy)})
    poll(lambda: True if bpp.asic.get_entry(BP,bpp.bridge_oid()).get(GROUP_ATTR) in (None,'oid:0x0') else None)


@pytest.mark.parametrize('invalid',['zero_id','zero_index','negative_index','unknown_index','short','extra'])
def test_binding_rejects_invalid_input_without_unknown_key(bpp,bpp_fpm,invalid):
    install(bpp,bpp_fpm); index=bpp_fpm.ifindex()
    expected={'nexthop_group':group_key(bpp)}; exact(bpp,BINDING,bpp.po,expected)
    payload=struct.pack('=iI',index,bpp.group_id+1)
    data={'zero_id':binding_frame(index,0),'zero_index':binding_frame(0,1),
          'negative_index':binding_frame(-1,1),'unknown_index':binding_frame(2147483647,1),
          'short':frame(147,payload[:-1]),'extra':frame(147,payload+b'\x00'*4)}[invalid]
    bpp_fpm.send(data); bpp_fpm.barrier()
    assert bpp.app_db.get_entry(BINDING,bpp.po)==expected
    assert 'unknown' not in bpp.app_db.get_keys(BINDING)
    bpp_fpm.send(group_frame(bpp.group_id+1,[(bpp.member_id,bpp.ip,bpp.mac)]))
    bpp_fpm.send(binding_frame(index,bpp.group_id+1))
    exact(bpp,BINDING,bpp.po,{'nexthop_group':group_key(bpp,bpp.group_id+1)})


def test_binding_delete_after_interface_removal_and_stale_index_after_recreation(bpp,bpp_fpm):
    name='BppFpm999'; install(bpp,bpp_fpm)
    run(bpp.dvs,['ip','link','add',name,'type','dummy'])
    try:
        old=int(run(bpp.dvs,['cat','/sys/class/net/'+name+'/ifindex']))
        bpp_fpm.send(binding_frame(old,bpp.group_id)); key=group_key(bpp)
        exact(bpp,BINDING,name,{'nexthop_group':key})
        run(bpp.dvs,['ip','link','del',name]); bpp_fpm.send(binding_frame(old,0,deleting=True))
        bpp.app_db.wait_for_deleted_entry(BINDING,name)
        run(bpp.dvs,['ip','link','add',name,'type','dummy'])
        new=int(run(bpp.dvs,['cat','/sys/class/net/'+name+'/ifindex'])); assert new!=old
        bpp_fpm.send(binding_frame(new,bpp.group_id)); exact(bpp,BINDING,name,{'nexthop_group':key})
        bpp_fpm.send(binding_frame(old,0,deleting=True)); bpp_fpm.barrier()
        assert bpp.app_db.get_entry(BINDING,name)=={'nexthop_group':key}
    finally:
        bpp.delete_app(BINDING,name); bpp.dvs.runcmd(['ip','link','del',name])


@pytest.mark.parametrize('ip',['10.10.10.2','2001:db8::2'])
@pytest.mark.parametrize('kind',[0,1])
@pytest.mark.parametrize('producer',['crafted','reference_cpp'])
def test_member_ipv4_ipv6_and_type_roundtrip_exact_rows(bpp,bpp_fpm,ip,kind,producer):
    identifier=0x4fffffff; label='l3' if kind else 'l2'
    data=(bpp_fpm.encode('member',identifier,'add',kind,ip,bpp.mac) if producer=='reference_cpp'
          else member_frame(identifier,ip,kind=kind))
    bpp_fpm.send(data); key=member_key(bpp,ip,label)
    exact(bpp,OBJECTS,key,member_row(ip,kind=label))
    assert 'vni' not in bpp.app_db.get_entry(OBJECTS,key)
    data=(bpp_fpm.encode('member',identifier,'del',kind,ip,bpp.mac) if producer=='reference_cpp'
          else member_frame(identifier,ip,kind=kind,deleting=True))
    bpp_fpm.send(data); bpp.app_db.wait_for_deleted_entry(OBJECTS,key)
    # A new object can reuse the same FPM key after an explicit withdrawal.
    bpp_fpm.send(member_frame(identifier,ip,kind=1-kind))
    replacement=member_key(bpp,ip,'l2' if kind else 'l3'); assert replacement==key
    bpp_fpm.send(member_frame(identifier,ip,kind=1-kind,deleting=True))
    bpp.app_db.wait_for_deleted_entry(OBJECTS,replacement)
    bpp_fpm.send(data)


@pytest.mark.parametrize('invalid',['short','extra','zero_id','type','family','zero_mac','multicast_mac','zero_vtep_ipv4','zero_vtep_ipv6'])
def test_member_invalid_payload_preserves_accepted_row(bpp,bpp_fpm,invalid):
    identifier=bpp.member_id; bpp_fpm.send(member_frame(identifier,bpp.ip))
    key=member_key(bpp); expected=member_row(bpp.ip)
    payload=member_frame(identifier,'10.10.10.3')[20:]
    if invalid=='short': payload=payload[:-1]
    if invalid=='extra': payload+=b'\x00'*4
    if invalid=='zero_id': payload=b'\x00'*4+payload[4:]
    if invalid=='type': payload=payload[:4]+b'\x02'+payload[5:]
    if invalid=='family': payload=payload[:5]+b'\xff'+payload[6:]
    if invalid=='zero_mac': payload=payload[:24]+b'\x00'*6+payload[30:]
    if invalid=='multicast_mac': payload=payload[:24]+bytes.fromhex('010000000002')+payload[30:]
    if invalid.startswith('zero_vtep'):
        family=socket.AF_INET6 if invalid.endswith('ipv6') else socket.AF_INET
        payload=payload[:5]+bytes([family])+payload[6:8]+b'\x00'*16+payload[24:]
    bpp_fpm.send(frame(149,payload)); bpp_fpm.barrier()
    assert bpp.app_db.get_entry(OBJECTS,key)==expected
    assert not bpp.app_db.get_entry(OBJECTS,'0')
    bpp_fpm.send(member_frame(identifier,bpp.ip,deleting=True))
    bpp.app_db.wait_for_deleted_entry(OBJECTS,key)
    bpp_fpm.send(member_frame(identifier,'10.10.10.3')); assert member_key(bpp,'10.10.10.3')==key


@pytest.mark.parametrize('producer',['crafted','reference_cpp'])
def test_group_unsigned_sort_empty_replacement_and_delete_roundtrip(bpp,bpp_fpm,producer):
    members=[0x40000001,0x40000007,0x4fffffff]
    data=(bpp_fpm.encode('group',bpp.group_id,'add',*reversed(members)) if producer=='reference_cpp'
          else group_frame(bpp.group_id,members))
    bpp_fpm.send(data)
    for identifier in members:
        exact(bpp,OBJECTS,str(identifier),member_row(bpp.ip))
    # Each FPM Member ID remains a distinct Group member.
    esi=bytes(range(10)) if producer=='reference_cpp' else group_esi(bpp.group_id)
    key=group_key(bpp,esi=esi)
    exact(bpp,OBJECTS,key,group_row(bpp.group_id,members,esi))
    bpp_fpm.send(group_frame(bpp.group_id,[],esi=esi))
    exact(bpp,OBJECTS,key,group_row(bpp.group_id,[],esi))
    data=(bpp_fpm.encode('group',bpp.group_id,'del') if producer=='reference_cpp'
          else group_frame(bpp.group_id,[],deleting=True))
    bpp_fpm.send(data); bpp.app_db.wait_for_deleted_entry(OBJECTS,key)
    bpp_fpm.send(data)


def test_deferred_l2_group_member_creates_no_next_hop_and_does_not_block_l3(bpp,bpp_fpm):
    bpp.policy(); before=set(bpp.asic.get_keys(NH))
    deferred=(bpp.member_id,'2001:db8::2','00:00:00:00:00:00',0)
    bpp_fpm.send(group_frame(bpp.group_id,[deferred])); bpp_fpm.send(binding_frame(bpp_fpm.ifindex(),bpp.group_id))
    member_key(bpp,'2001:db8::2','l2'); bpp_fpm.barrier()
    assert set(bpp.asic.get_keys(NH))==before
    # Keep the deferred L2 Member's identity. A different L3 peer must have
    # its own FRR ID; changing one ID's Member identity is rejected.
    ready=(bpp.member_id+1,bpp.ip,bpp.mac)
    bpp_fpm.send(group_frame(bpp.group_id,[deferred,ready]))
    bpp.wait(reconciliation_state='STEADY')
    member_key(bpp,'2001:db8::2','l2'); assert len(set(bpp.asic.get_keys(NH))-before)==1


@pytest.mark.parametrize('invalid',['truncated_header','truncated_members','extra','over_count','zero_id','zero_member','duplicate','unsorted'])
def test_group_invalid_count_length_or_ids_preserve_row(bpp,bpp_fpm,invalid):
    bpp_fpm.send(group_frame(bpp.group_id,[bpp.member_id])); key=group_key(bpp)
    expected=group_row(bpp.group_id,[member_key(bpp)])
    exact(bpp,OBJECTS,key,expected)
    data={'truncated_header':frame(151,struct.pack('=I',bpp.group_id)),
          'truncated_members':group_frame(bpp.group_id,[0x40000001],count=2),
          'extra':group_frame(bpp.group_id,[0x40000001],count=0),
          'over_count':group_frame(bpp.group_id,[],count=4097),
          'zero_id':group_frame(0,[0x40000001]),'zero_member':group_frame(bpp.group_id,[0]),
          'duplicate':group_frame(bpp.group_id,[0x40000001,0x40000001]),
          'unsorted':group_frame(bpp.group_id,[0x4fffffff,0x40000001])}[invalid]
    bpp_fpm.send(data); bpp_fpm.barrier()
    assert bpp.app_db.get_entry(OBJECTS,key)==expected
    assert not bpp.app_db.get_entry(OBJECTS,'0')
    bpp_fpm.send(group_frame(bpp.group_id,[])); exact(bpp,OBJECTS,key,group_row(bpp.group_id,[]))


@pytest.mark.parametrize('row_kind',['member','group'])
def test_foreign_producer_collision_add_delete_and_reconnect_preserve_row(bpp,bpp_fpm,row_kind):
    identifier = bpp.member_id if row_kind == 'member' else bpp.group_id
    fields={'remote_vtep':'10.10.10.99'} if row_kind=='member' else {'nexthop_group':''}
    bpp.app(OBJECTS,str(identifier),fields)
    exact(bpp,OBJECTS,identifier,fields)
    if row_kind == 'member':
        added = member_frame(identifier,bpp.ip)
        deleted = member_frame(identifier,bpp.ip,deleting=True)
    else:
        added = group_frame(identifier,[])
        deleted = group_frame(identifier,[],deleting=True)
    # FRR IDs are currently used directly. A foreign row at the same ID must
    # survive the conflicting FPM SET, its DEL, and a new FPM session.
    bpp_fpm.send(added)
    bpp_fpm.barrier()
    assert bpp.app_db.get_entry(OBJECTS,str(identifier)) == fields
    bpp_fpm.send(deleted)
    bpp_fpm.barrier()
    assert bpp.app_db.get_entry(OBJECTS,str(identifier)) == fields
    bpp_fpm.disconnect(); replacement=FpmSession(bpp)
    try: assert bpp.app_db.get_entry(OBJECTS,str(identifier)) == fields
    finally: replacement.close()


@pytest.mark.parametrize('failure',['disconnect','crash'])
@pytest.mark.parametrize('admin',['AUTO','PRIMARY','PROTECTION'])
@pytest.mark.parametrize('revertive',[False,True])
def test_fpm_staged_replay_keeps_config_and_unchanged_objects(bpp,bpp_fpm,failure,admin,revertive):
    bpp.policy(admin,revertive,wtr=2000); install(bpp,bpp_fpm)
    path='PROTECTION' if admin=='PROTECTION' else 'PRIMARY'; bpp.path(path)
    saved=bpp.config.get_entry(CONFIG,bpp.po)
    key=group_key(bpp); member=member_key(bpp)
    old_group=bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]
    old_peers={oid:bpp.asic.get_entry(NH,oid) for oid in bpp.asic.get_keys(NH)
               if bpp.asic.get_entry(NH,oid).get('SAI_NEXT_HOP_ATTR_IP')==bpp.ip}
    assert old_peers
    if failure=='crash': restart_fpmsyncd_after_sigkill(bpp.dvs)
    bpp_fpm.disconnect()
    assert bpp.app_db.get_entry(BINDING,bpp.po)=={'nexthop_group':key}
    replacement=FpmSession(bpp,initial_replay=False)
    try:
        # Replaying the same FPM IDs and objects keeps the attachment.
        wire_group=bpp.group_id; wire_member=bpp.member_id
        replacement.send(binding_frame(replacement.ifindex(),wire_group))
        replacement.send(group_frame(wire_group,[(wire_member,bpp.ip,bpp.mac)],esi=group_esi(bpp.group_id)))
        replacement.barrier(); assert_fpm_path(bpp,path)
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==old_group
        replacement.finish()
        exact(bpp,BINDING,bpp.po,{'nexthop_group':key})
        exact(bpp,OBJECTS,member,member_row(bpp.ip))
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==old_group
        for oid,attrs in old_peers.items(): assert bpp.asic.get_entry(NH,oid)==attrs
        assert bpp.config.get_entry(CONFIG,bpp.po)==saved and admin in bpp.show()
        bpp.link(False); bpp.path('PROTECTION'); bpp.link(True)
        if admin=='PRIMARY' or (admin=='AUTO' and revertive):
            bpp.wait_runtime(wtr_state='WAIT_TO_RESTORE'); bpp.path('PRIMARY')
        else: stable(lambda: assert_fpm_path(bpp,'PROTECTION'),duration=3)
    finally: replacement.close()


def test_same_session_wrong_object_kind_cannot_overwrite_or_delete(bpp,bpp_fpm):
    bpp_fpm.send(member_frame(bpp.member_id,bpp.ip)); key=member_key(bpp); expected=member_row(bpp.ip)
    bpp_fpm.send(group_frame(bpp.member_id,[1])); bpp_fpm.send(group_frame(bpp.member_id,[],deleting=True))
    bpp_fpm.barrier(); assert bpp.app_db.get_entry(OBJECTS,key)==expected


def test_cli_through_fpm_and_swss_show_reports_confirmed_readback(bpp,bpp_fpm):
    for field,value in [('protection_mode','software'),('admin_mode','auto'),('revertive','false'),('wait_to_restore_time_ms','5000')]:
        run(bpp.dvs,['config','portchannel','protection',bpp.po,field,value])
    bpp.wait(admin_mode='AUTO'); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    assert 'PRIMARY' in bpp.show() and 'STEADY' in bpp.show()
    bpp.link(False); bpp.path('PROTECTION')
    from dvslib.dvs_bridge_port_protection import parse_show
    values=parse_show(bpp.show(),bpp.po)
    assert values['ADMIN_MODE']=='AUTO' and values['STATE'].strip()=='PROTECTION'
    assert 'PROGRAMMED_SAI_ADMIN_MODE' not in values
    for field in ['T_RECONCILE_ARMED_AT','LAST_ARBITRATION_SOURCE','LAST_CACHE_UPDATE']: assert field in values


def test_largest_transport_sized_group_is_decoded_without_count_wrap(bpp,bpp_fpm):
    # Distinct deferred Members exercise every record without turning a
    # transport-boundary test into a 510-peer hardware scale test.
    members=[(0x40000001+i,'10.11.%d.%d'%(i//250,i%250+1),'00:00:00:00:00:00',0) for i in range(510)]
    data=group_frame(bpp.group_id,members); assert len(data)==16360 and len(data)<=16384
    bpp_fpm.send(data); key=group_key(bpp)
    row=bpp.app_db.get_entry(OBJECTS,key); ids=row['nexthop_group'].split(',')
    assert len(ids)==len(set(ids))==510
    assert ids==sorted(ids,key=int)
    for identifier,(_,ip,_,_) in zip(ids,members): exact(bpp,OBJECTS,identifier,member_row(ip,kind='l2'))


@pytest.mark.parametrize('object_kind',['member','group'])
def test_malformed_delete_cannot_withdraw_an_accepted_object(bpp,bpp_fpm,object_kind):
    if object_kind=='member':
        data=member_frame(bpp.member_id,bpp.ip); bpp_fpm.send(data); key=member_key(bpp)
        malformed=frame(150,data[20:-1])
    else:
        bpp_fpm.send(group_frame(bpp.group_id,[bpp.member_id])); key=group_key(bpp)
        malformed=group_frame(bpp.group_id,[],deleting=True,count=1)
    expected=bpp.app_db.get_entry(OBJECTS,key)
    bpp_fpm.send(malformed); bpp_fpm.barrier(); assert bpp.app_db.get_entry(OBJECTS,key)==expected


@pytest.mark.parametrize('failure',['disconnect','crash'])
@pytest.mark.parametrize('ids',[(12001,12002,12003),(0xfffffffe,0xffffffff,0x80000001)])
def test_real_kernel_fdbsyncd_members_groups_and_asic_objects_survive_fpm_reset(bpp,bpp_fpm,failure,ids):
    # Actual kernel RTM_NEWNEXTHOP notifications -> actual fdbsyncd. Legacy
    # rows have ONLY remote_vtep or nexthop_group, not synthetic type/owner tags.
    first,second,group=ids; ips=['10.10.10.22','10.10.10.23']
    created=[]; legacy={}
    try:
        for identifier,ip in zip([first,second],ips):
            bpp.app('VXLAN_REMOTE_VNI_TABLE',bpp.vlan+':'+ip,{'vni':'99999'})
            poll(lambda: True if any(bpp.asic.get_entry(TUNNEL,k).get('SAI_TUNNEL_ATTR_ENCAP_DST_IP')==ip
                                    for k in bpp.asic.get_keys(TUNNEL)) else None)
            run(bpp.dvs,['ip','nexthop','add','id',str(identifier),'via',ip,'fdb'])
            created.append(identifier)
            legacy[str(identifier)]={'remote_vtep':ip}
            exact(bpp,OBJECTS,str(identifier),legacy[str(identifier)])
        run(bpp.dvs,['ip','nexthop','add','id',str(group),'group',str(first)+'/'+str(second),'fdb'])
        created.append(group); legacy[str(group)]={'nexthop_group':str(first)+','+str(second)}
        exact(bpp,OBJECTS,str(group),legacy[str(group)])
        member_table='ASIC_STATE:SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER'
        def hardware():
            hops={oid:bpp.asic.get_entry(NH,oid) for oid in bpp.asic.get_keys(NH)
                  if bpp.asic.get_entry(NH,oid).get('SAI_NEXT_HOP_ATTR_IP') in ips}
            members={oid:bpp.asic.get_entry(member_table,oid) for oid in bpp.asic.get_keys(member_table)
                     if bpp.asic.get_entry(member_table,oid).get('SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID') in hops}
            groups={attrs['SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID'] for attrs in members.values()}
            if len(hops)!=2 or len(members)!=2 or len(groups)!=1: return None
            tunnel_ids={attrs['SAI_NEXT_HOP_ATTR_TUNNEL_ID'] for attrs in hops.values()}
            return {NH:hops,member_table:members,
                    NHG:{oid:bpp.asic.get_entry(NHG,oid) for oid in groups},
                    TUNNEL:{oid:bpp.asic.get_entry(TUNNEL,oid) for oid in tunnel_ids}}
        snapshot=poll(hardware)
        bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
        # A colliding FPM key is rejected; kernel rows and ASIC objects remain owned by fdbsyncd.
        for identifier in ids:
            bpp_fpm.send(member_frame(identifier,bpp.ip))
            bpp_fpm.send(member_frame(identifier,bpp.ip,deleting=True))
            bpp_fpm.send(group_frame(identifier,[bpp.member_id]))
            bpp_fpm.send(group_frame(identifier,[],deleting=True))
        bpp_fpm.barrier()
        if failure=='crash': restart_fpmsyncd_after_sigkill(bpp.dvs)
        bpp_fpm.disconnect()
        replacement=FpmSession(bpp,initial_replay=False)
        try: replacement.finish() # Complete empty snapshot retires only FPM identities.
        finally: replacement.close()
        bpp.app_db.wait_for_deleted_entry(BINDING,bpp.po)
        def unchanged():
            for key,row in legacy.items(): assert bpp.app_db.get_entry(OBJECTS,key)==row
            for table,rows in snapshot.items():
                for oid,attrs in rows.items(): assert bpp.asic.get_entry(table,oid)==attrs
        stable(unchanged,duration=2)
        assert bpp.config.get_entry(CONFIG,bpp.po)['admin_mode']=='AUTO'
        # fdbsyncd's own cache must still drive legitimate group maintenance.
        run(bpp.dvs,['ip','nexthop','del','id',str(first)]); created.remove(first)
        bpp.app_db.wait_for_deleted_entry(OBJECTS,str(first))
        exact(bpp,OBJECTS,str(group),{'nexthop_group':str(second)})
    finally:
        for identifier in reversed(created):
            run(bpp.dvs,['ip','nexthop','del','id',str(identifier)])
            bpp.app_db.wait_for_deleted_entry(OBJECTS,str(identifier))
        for ip in ips: bpp.delete_app('VXLAN_REMOTE_VNI_TABLE',bpp.vlan+':'+ip)


@pytest.mark.parametrize('missing_members',[False,True])
def test_hld_empty_or_orphan_group_sweeps_only_after_complete_replay(bpp,bpp_fpm,missing_members):
    bpp.policy(); before=set(bpp.asic.get_keys(NHG))
    bpp_fpm.send(group_frame(bpp.group_id,[bpp.member_id] if missing_members else []))
    key=group_key(bpp); row=bpp.app_db.get_entry(OBJECTS,key)
    if missing_members:
        member=member_key(bpp); bpp_fpm.send(member_frame(bpp.member_id,bpp.ip,deleting=True))
        bpp.app_db.wait_for_deleted_entry(OBJECTS,member)
    restart_fpmsyncd_after_sigkill(bpp.dvs); bpp_fpm.disconnect()
    exact(bpp,OBJECTS,key,row)
    replacement=FpmSession(bpp,initial_replay=False)
    try:
        replacement.barrier(); exact(bpp,OBJECTS,key,row)
        replacement.finish(); bpp.app_db.wait_for_deleted_entry(OBJECTS,key)
        poll(lambda: True if set(bpp.asic.get_keys(NHG))==before else None)
        assert bpp.config.get_entry(CONFIG,bpp.po)['admin_mode']=='AUTO'
    finally: replacement.close()


def test_duplicate_replay_done_keeps_confirmed_path(bpp,bpp_fpm):
    bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    before=bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]
    bpp_fpm.finish(); bpp_fpm.finish(); assert_fpm_path(bpp,'PRIMARY')
    bpp_fpm.send(frame(153,b'\x00'*4)); bpp_fpm.barrier(); assert_fpm_path(bpp,'PRIMARY')
    assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==before


@pytest.mark.parametrize('invalid',['zero_mac','zero_vtep_ipv4','zero_vtep_ipv6'])
def test_group_with_invalid_last_member_publishes_no_partial_snapshot(bpp,bpp_fpm,invalid):
    first,second=0x40002001,0x40002002
    valid=group_frame(bpp.group_id,[(first,bpp.ip,bpp.mac),(second,'10.10.10.3',bpp.mac)])
    payload=bytearray(valid[20:]); start=20+32
    if invalid=='zero_mac': payload[start+24:start+30]=b'\x00'*6
    else:
        payload[start+5]=socket.AF_INET6 if invalid.endswith('ipv6') else socket.AF_INET
        payload[start+8:start+24]=b'\x00'*16
    before={key:bpp.app_db.get_entry(OBJECTS,key) for key in bpp.app_db.get_keys(OBJECTS)}
    bpp_fpm.send(frame(151,payload)); bpp_fpm.barrier()
    assert {key:bpp.app_db.get_entry(OBJECTS,key) for key in bpp.app_db.get_keys(OBJECTS)}==before
    bpp_fpm.send(valid); key=group_key(bpp)
    exact(bpp,OBJECTS,key,group_row(bpp.group_id,[member_key(bpp),member_key(bpp,'10.10.10.3')]))


@pytest.mark.parametrize('object_kind',['member','group'])
def test_packed_payload_is_rejected_without_changing_natural_row(bpp,bpp_fpm,object_kind):
    if object_kind=='member':
        valid=member_frame(bpp.member_id,bpp.ip); payload=valid[20:]
        packed=payload[:6]+payload[8:30]; kind=149
        bpp_fpm.send(valid); key=member_key(bpp)
    else:
        valid=group_frame(bpp.group_id,[bpp.member_id]); payload=valid[20:]; record=payload[20:]
        packed=payload[:18]+record[:6]+record[8:30]; kind=151
        bpp_fpm.send(valid); key=group_key(bpp)
    expected=bpp.app_db.get_entry(OBJECTS,key)
    bpp_fpm.send(frame(kind,packed)); bpp_fpm.barrier(); assert bpp.app_db.get_entry(OBJECTS,key)==expected


def test_native_padding_is_ignored_for_member_and_inline_group(bpp,bpp_fpm):
    member=bytearray(member_frame(bpp.member_id,bpp.ip)[20:])
    for offset in (6,7,30,31): member[offset]=0xa5
    bpp_fpm.send(frame(149,member)); member_key(bpp)
    group=bytearray(group_frame(bpp.group_id,[bpp.member_id])[20:]); group[18:20]=b'\xa5\xa5'; group[20:]=member
    bpp_fpm.send(frame(151,group)); key=group_key(bpp)
    exact(bpp,OBJECTS,key,group_row(bpp.group_id,[member_key(bpp)]))


def test_repeated_reconnect_releases_accepted_fpm_socket(bpp,bpp_fpm):
    import json
    pid=int(run(bpp.dvs,['supervisorctl','pid','fpmsyncd']).strip())
    script='''import json,os,sys
root='/proc/'+sys.argv[1]+'/fd'
links=[]
for name in os.listdir(root):
 try: links.append(os.readlink(root+'/'+name))
 except FileNotFoundError: pass
print(json.dumps(sorted(value for value in links if value.startswith('socket:['))))
'''
    def sockets():
        assert int(run(bpp.dvs,['supervisorctl','pid','fpmsyncd']).strip())==pid
        return set(json.loads(run(bpp.dvs,['python3','-c',script,str(pid)])))
    session=bpp_fpm; session.barrier(); connected=sockets(); session.disconnect()
    closed=poll(lambda: value if len(value:=sockets())==len(connected)-1 else None)
    try:
        for _ in range(5):
            session=FpmSession(bpp); session.barrier()
            assert len(sockets())==len(closed)+1
            session.disconnect(); poll(lambda: True if len(sockets())==len(closed) else None)
    finally: session.close()


@pytest.mark.parametrize('interruption',['disconnect','invalid_marker','malformed_binding'])
def test_incomplete_snapshot_preserves_objects_until_a_new_valid_session(bpp,bpp_fpm,interruption):
    bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    key=group_key(bpp); oid=bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]
    bpp_fpm.disconnect(); replacement=FpmSession(bpp,initial_replay=False)
    try:
        replacement.send(group_frame(0x8ffffffe,[(0x4ffffffe,'10.10.10.3',bpp.mac)]))
        if interruption=='invalid_marker': replacement.send(frame(153,b'\x00'*4))
        elif interruption=='malformed_binding': replacement.send(frame(147,b'\x00'*4))
        if interruption!='disconnect':
            replacement.send(frame(153,b'')); replacement.expect_disconnect()
        else:
            replacement.barrier()
        exact(bpp,BINDING,bpp.po,{'nexthop_group':key})
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==oid
        replacement.disconnect()
        final=FpmSession(bpp,initial_replay=False)
        try:
            final.finish(); bpp.app_db.wait_for_deleted_entry(BINDING,bpp.po)
            bpp.asic.wait_for_deleted_entry(NHG,oid)
        finally: final.close()
    finally: replacement.close()


def test_reused_fpm_ids_with_new_identity_reject_replay(bpp,bpp_fpm):
    bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    old=group_key(bpp); member=member_key(bpp); oid=bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]
    bpp_fpm.disconnect(); replacement=FpmSession(bpp,initial_replay=False)
    new_esi=bytes.fromhex('0000000000000000ffee')
    try:
        replacement.send(binding_frame(replacement.ifindex(),bpp.group_id))
        replacement.send(group_frame(bpp.group_id,[(bpp.member_id,'10.10.10.3',bpp.mac)],esi=new_esi))
        replacement.barrier(); exact(bpp,BINDING,bpp.po,{'nexthop_group':old})
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==oid
        replacement.send(frame(153,b''))
        replacement.expect_disconnect()
        exact(bpp,BINDING,bpp.po,{'nexthop_group':old})
        exact(bpp,OBJECTS,member,member_row(bpp.ip))
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==oid
    finally: replacement.close()


def test_replay_same_esi_replaces_member_identity_without_rebuilding_group(bpp,bpp_fpm):
    bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    group=group_key(bpp); member=member_key(bpp)
    oid=bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]
    old_hops={key for key in bpp.asic.get_keys(NH)
              if bpp.asic.get_entry(NH,key).get('SAI_NEXT_HOP_ATTR_IP')==bpp.ip}
    assert old_hops
    bpp.link(False); bpp.path('PROTECTION'); bpp_fpm.disconnect()
    replacement=FpmSession(bpp,initial_replay=False)
    try:
        wire_group=bpp.group_id
        replacement.send(binding_frame(replacement.ifindex(),wire_group))
        replacement.send(group_frame(wire_group,[(bpp.member_id+1,'10.10.10.3',bpp.mac)],
                                     esi=group_esi(bpp.group_id)))
        replacement.barrier()
        exact(bpp,BINDING,bpp.po,{'nexthop_group':group})
        exact(bpp,OBJECTS,member,member_row(bpp.ip))
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==oid
        replacement.finish()
        new_member=member_key(bpp,'10.10.10.3'); assert new_member==str(bpp.member_id+1)
        assert group_key(bpp)==group
        exact(bpp,OBJECTS,group,group_row(bpp.group_id,[new_member]))
        bpp.path('PROTECTION')
        assert bpp.asic.get_entry(BP,bpp.bridge_oid())[GROUP_ATTR]==oid
        bpp.app_db.wait_for_deleted_entry(OBJECTS,member)
        for hop in old_hops: bpp.asic.wait_for_deleted_entry(NH,hop)
        poll(lambda: True if any(bpp.asic.get_entry(NH,key).get('SAI_NEXT_HOP_ATTR_IP')=='10.10.10.3'
                                for key in bpp.asic.get_keys(NH)) else None)
    finally: replacement.close()


def test_known_empty_group_publishes_binding_and_orch_waits_for_usable_peer(bpp,bpp_fpm):
    bpp.policy(); bpp.link(False)
    bpp_fpm.send(binding_frame(bpp_fpm.ifindex(),bpp.group_id))
    bpp_fpm.send(group_frame(bpp.group_id,[])); group=group_key(bpp)
    exact(bpp,BINDING,bpp.po,{'nexthop_group':group})
    exact(bpp,OBJECTS,group,group_row(bpp.group_id,[]))
    bpp_fpm.barrier(); bpp.wait(reconciliation_state='INCONSISTENT')
    assert bpp.asic.get_entry(BP,bpp.bridge_oid()).get(GROUP_ATTR,'oid:0x0')=='oid:0x0'
    bpp_fpm.send(group_frame(bpp.group_id,[(bpp.member_id,bpp.ip,bpp.mac)]))
    bpp.path('PROTECTION')
    exact(bpp,BINDING,bpp.po,{'nexthop_group':group})


def test_unknown_group_binding_stays_parked_after_marker_and_resolves_incrementally(bpp):
    bpp.policy(); session=FpmSession(bpp,initial_replay=False)
    try:
        session.send(binding_frame(session.ifindex(),bpp.group_id))
        session.finish()
        assert not bpp.app_db.get_entry(BINDING,bpp.po)
        session.send(group_frame(bpp.group_id,[(bpp.member_id,bpp.ip,bpp.mac)]))
        exact(bpp,BINDING,bpp.po,{'nexthop_group':group_key(bpp)})
        bpp.path('PRIMARY')
    finally: session.close()


def test_rejected_snapshot_disconnects_and_new_session_can_commit(bpp,bpp_fpm):
    bpp.policy(); install(bpp,bpp_fpm); bpp.path('PRIMARY')
    old=group_key(bpp)
    bpp_fpm.disconnect(); session=FpmSession(bpp,initial_replay=False)
    new_esi=bytes.fromhex('0000000000000000ffed')
    try:
        session.send(frame(147,b'\x00'*4)); session.send(frame(153,b''))
        session.expect_disconnect()
        exact(bpp,BINDING,bpp.po,{'nexthop_group':old})
        assert not any(bpp.app_db.get_entry(OBJECTS,key).get('esi')==new_esi.hex(':')
                       for key in bpp.app_db.get_keys(OBJECTS))
        session.disconnect()
        replacement=FpmSession(bpp,initial_replay=False)
        try:
            new_group=bpp.group_id+1
            replacement.send(binding_frame(replacement.ifindex(),new_group))
            replacement.send(group_frame(new_group,[(bpp.member_id,bpp.ip,bpp.mac)],esi=new_esi))
            replacement.finish()
            new=group_key(bpp,esi=new_esi); assert new!=old
            exact(bpp,BINDING,bpp.po,{'nexthop_group':new})
            bpp.app_db.wait_for_deleted_entry(OBJECTS,old)
            bpp.path('PRIMARY')
        finally: replacement.close()
    finally: session.close()
