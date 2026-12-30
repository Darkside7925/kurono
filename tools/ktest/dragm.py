# dragm.py TREE TAG "FLAGS" [probe] : boot TREE at 2560x1600 with a live wallpaper, the ring-3 terminal, Files
# and Firefox with the animation page; drag the terminal, Files over Firefox, Firefox itself; print per scene the
# share of one pass frames, refusal reasons, pixels and ms.
import sys,os,re,time,shutil,threading,functools,math
T=sys.argv[1]; tag=sys.argv[2]; fl=sys.argv[3]; probe=len(sys.argv)>4
S=os.environ.get('DRAGM_OUT','$HOME/kw/drawrev_fast/dragm_out')
sys.path.insert(0,T+'/tools/ktest'); sys.dont_write_bytecode=True
os.environ.setdefault('KTEST_HOME','$HOME/kw/drawrev_fast')
import klib; from states import PORT
from http.server import ThreadingHTTPServer,SimpleHTTPRequestHandler
class Q(SimpleHTTPRequestHandler):
    def log_message(self,*a): pass
try: threading.Thread(target=ThreadingHTTPServer(('127.0.0.1',PORT),functools.partial(Q,directory=T+'/tools/ktest/web')).serve_forever,daemon=True).start()
except OSError: pass
F=('kurono.wallpaper.live=kurono:G.KVD kurono.fcprof=1 kurono.wl.rate=1 kurono.kui.open=terminal,files '
   'kurono.gui.run=firefox+http://10.0.2.100:%d/anim.html '%PORT)
sig=klib.build_signature(T); base=klib.prepared_disk(T,sig)
d='$HOME/kw/drawrev_fast/dragm_'+tag; shutil.rmtree(d,ignore_errors=True); os.makedirs(d)
out=S+'/shots'; os.makedirs(out,exist_ok=True)
m=None
try:
    with klib.vm_slot(4):
        klib.overlay(d+'/disk.qcow2',base)
        with klib.fatmount(d+'/disk.qcow2') as mnt:
            klib.put_flags(mnt,T,F+fl,d)
            shutil.copyfile('$HOME/kw/prebuilt/setup_g2560x1600.kvd',mnt+'/G.KVD')
            for n in ('WINKD.BGR','WINKL.BGR'): shutil.copyfile(T+'/build/pack/'+n,mnt+'/'+n)
        shutil.copyfile(klib.GOLD+'/laptop.vars',d+'/vars'); klib.path5(d+'/vars')
        m=klib.Machine(d,d+'/disk.qcow2',d+'/vars',d+'/ram',res='2560x1600')
        klib.boot_menu(m)
        m.expect(r'kanim raf',200,'firefox did not open'); time.sleep(15)
        m.snap('start'); 
        for f in os.listdir(d):
            if f.endswith('.png'): shutil.copy(d+'/'+f,out+'/%s_%s'%(tag,f))
        if probe:
            m.click(1004,1560); time.sleep(3); m.snap('files'); shutil.copy(d+'/files.png',out+'/'+tag+'_files.png'); raise SystemExit
        # scene: title bar point, and the clicks that raise the window first (2560x1600, seen on screenshots)
        P=[('terminal',(640,160,[(640,160)])),('files',(1058,515,[(1004,1560)])),('firefox',(1375,279,[(1375,279)]))]
        def btn(down): m.cmd('input-send-event',{'events':[{'type':'btn','data':{'button':'left','down':down}}]})
        for name,(x,y,pre) in P:
            for k in pre: m.click(*k); time.sleep(.8)
            m.move(x,y); time.sleep(.3); btn(True); time.sleep(.2)
            mark=os.path.getsize(m.log); t0=time.time(); px,py=x,y
            while time.time()-t0<24:
                a=(time.time()-t0)*2*math.pi/4
                px,py=x+int(500*math.sin(a)), y+int(250*(1-math.cos(a)))
                m.move(px,py); time.sleep(1/125)
            end=os.path.getsize(m.log)
            m.snap('hold_'+name); shutil.copy(d+'/hold_%s.png'%name,out+'/%s_hold_%s.png'%(tag,name))
            m.move(x,y); time.sleep(.3); btn(False); time.sleep(1.5)
            with open(m.log,'rb') as f:
                f.seek(mark); t=f.read(end-mark).decode('utf-8','replace')
            open(d+'/scene_%s.log'%name,'w').write(t); shutil.copy(d+'/scene_%s.log'%name,out+'/%s_%s.log'%(tag,name))
            R=[(dict((k,int(v)) for k,v in re.findall(r'(\w+)=(\d+)',h)),kind) for l in t.split('\n') if '[fcost]' in l
               for kind,h in zip(('full','part'),re.findall(r'\| (?:full|part) (.*?)(?=\| |$)',l))]
            R=[(r,k) for r,k in R if r.get('n')]
            n=sum(r['n'] for r,k in R) or 1
            avg=lambda key:sum(r.get(key,0)*r['n'] for r,k in R)/n
            one=[l for l in t.split('\n') if re.search('onepass',l,re.I)]
            H=[l for l in t.split('\n') if '[framehist] wp=on' in l]
            hs={k:sum(int(x) for l in H for x in re.findall(r' %s=(\d+)'%k,l)) for k in ('n','le2','le4.17','le6.9','le10','gt10')}
            over=100*(hs['le6.9']+hs['le10']+hs['gt10'])/hs['n'] if hs['n'] else -1
            print('%-8s frames %5d full%% %3.0f render_ms %5.2f present_ms %5.2f wins_ms %5.2f kpx %6.0f copykb %6.0f | hist n=%d over4.17=%.0f%% | load %.1f'%(name,n,
                100*sum(r['n'] for r,k in R if k=='full')/n,avg('render')/1000,avg('present')/1000,avg('wins')/1000,avg('kpx'),avg('copykb'),hs['n'],over,os.getloadavg()[0]),flush=True)
            for l in one[-3:]: print('   ',l[:260])
        print('panics',m.panics()[:2])
        for l in m.text().split('\n'):
            if '[drag' in l or '[wall]' in l: print(l[:700])
        shutil.copy(m.log,out+'/'+tag+'_full.log')
finally:
    if m: m.kill()
    shutil.rmtree(d,ignore_errors=True)
