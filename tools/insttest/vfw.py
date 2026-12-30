#!/usr/bin/env python3
import json, subprocess, sys, tempfile, os
GLOBAL='8be4df61-93ca-11d2-aa0d-00e098032b8c'
CD_ENTRY='01000000200055004500460049002000510045004d00550020004400560044002d0052004f004d00200051004d00300030003000300031002000000002010c00d041030a0000000001010600021f03120a000000ffff00007fff04004eac0881119f594d850ee21a522c59b2'
def cd_setup(vf, first=True):
    import struct
    set_vars(vf, {'Boot0001': bytes.fromhex(CD_ENTRY)})
    # read current order and prepend 1
    import tempfile, json, subprocess
    t=tempfile.mktemp(suffix='.json')
    subprocess.run(['virt-fw-vars','-i',vf,'--output-json',t], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    d=json.load(open(t)); vals=[]
    for v in d['variables']:
        if v['name']=='BootOrder':
            b=bytes.fromhex(v['data']); vals=[int.from_bytes(b[i:i+2],'little') for i in range(0,len(b),2)]
    os.unlink(t)
    if first: vals=[1]+[x for x in vals if x!=1]
    else: vals=[x for x in vals if x!=1]+[1]
    set_vars(vf, {'BootOrder': b''.join(struct.pack('<H',x) for x in vals)})
def set_vars(varsfile, sets):
    t1=tempfile.mktemp(suffix='.json'); t2=tempfile.mktemp(suffix='.json'); out=varsfile+'.tmp'
    subprocess.run(['virt-fw-vars','-i',varsfile,'--output-json',t1], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    d=json.load(open(t1)); vs=[v for v in d['variables'] if v['name'] not in sets]
    for k,v in sets.items():
        vs.append({'name':k,'guid':GLOBAL,'attr':7,'data':v.hex()})
    d['variables']=vs; json.dump(d,open(t2,'w'))
    subprocess.run(['virt-fw-vars','-i',varsfile,'--set-json',t2,'-o',out], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.replace(out, varsfile)
    os.unlink(t1); os.unlink(t2)
if __name__=='__main__':
    # vfw.py VARSFILE set BootNext 1 | del BootNext | print
    if sys.argv[2]=='bootnext':
        import struct
        set_vars(sys.argv[1], {'BootNext': struct.pack('<H', int(sys.argv[3]))})
    elif sys.argv[2]=='del':
        set_vars(sys.argv[1], {})
    elif sys.argv[2]=='bootorder':
        import struct
        set_vars(sys.argv[1], {'BootOrder': b''.join(struct.pack('<H', int(x)) for x in sys.argv[3:])})
