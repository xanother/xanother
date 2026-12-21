"""From the repository root run python3 tools/bench_latency.py build/baseline build/x12-server."""
import csv,sys,socket,tempfile,time,os,subprocess
from pathlib import Path
sys.path.insert(0,str(Path.cwd()))
from tests.e2e_core import cc,handshake,load_idl
idl=load_idl(Path('spec/x12-core.yaml'))
q=cc.wm.encode_request(idl,'x12_connection','sync',object_id=1,callback=10)
clock=time.perf_counter_ns
cpus=os.sched_getaffinity(0)
with tempfile.TemporaryDirectory() as tmp,open('latency.csv','w') as f:
 out=csv.writer(f)
 out.writerow(['affinity','server','round','ns'])
 for mode in ['free','pinned']:
    os.sched_setaffinity(0,cpus if mode=='free' else {min(cpus)})
    data={name:[] for name in sys.argv[1:]}
    for r in range(10):
        for name in list(data)[::1 if r%2==0 else -1]:
            path=Path(tmp)/'server'
            p=cc.spawn_server(name,path,['--width',1280,'--height',720])
            try:
                c=cc.Session(path,idl)
                handshake(c)
                assert not c.buf
                samples=[]
                for i in range(5500):
                    start=clock()
                    c.sock.sendall(q)
                    a=c.sock.recv(24,socket.MSG_WAITALL)
                    dt=clock()-start
                    assert len(a)==24 and int.from_bytes(a[4:8],'little')==10 and int.from_bytes(a[-4:],'little')==i+1
                    if i>=500:samples.append(dt)
                c.close()
                data[name].extend(samples)
                out.writerows((mode,name,r,v) for v in samples)
            finally:
                p.terminate()
                p.wait(timeout=5)
    for name,v in data.items():
        v.sort()
        print(mode,name,'p50 p95 p99 us',*[v[len(v)*q//100-1]/1000 for q in (50,95,99)],flush=True)
