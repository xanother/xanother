# SPDX-License-Identifier: MIT
"""PQ10 window to SDR, followed by a normal SDR frame on the same surface."""
from tests import e2e_render as t
import os,struct
def run(args):
    t.PPM.unlink(missing_ok=True)
    p=t.cc.spawn_server(t.ROOT/'build/x12-server',t.SOCK,
                        ['--width',16,'--height',16,'--ppm',t.PPM,*args])
    fd=os.memfd_create('pq',os.MFD_ALLOW_SEALING)
    try:
        s=t.cc.Session(t.SOCK,t.load_idl(t.ROOT/'spec/x12-core.yaml'))
        t.handshake(s)
        t.bind(s,'x12_compositor',2,10)
        t.bind(s,'x12_buffer_manager',1,11)
        os.ftruncate(fd,2048)
        s.request('x12_buffer_manager','create_shm_pool',11,fds=[fd],fd=0,size=2048,id=20)
        s.register('x12_shm_pool',20)
        s.request('x12_compositor','create_surface',10,id=30)
        s.register('x12_surface',30)
        t.role_up(s,12,30)
        def show(i,fmt,row):
            os.pwrite(fd,struct.pack('<4I',*row)*64,1024*i)
            s.request('x12_shm_pool','create_buffer',20,id=21+i,offset=1024*i,
                      width=16,height=16,stride=64,format=fmt)
            s.register('x12_buffer',21+i)
            s.request('x12_surface','set_buffer',30,buffer=21+i)
            s.request('x12_surface','damage',30,x=0,y=0,width=16,height=16)
            s.request('x12_surface','commit',30)
        show(0,0x30315150,[0,520*0x100401,769*0x100401,520<<20])
        def check(frame):
            a,b,c,d=[t.px(frame[2],16,i,0) for i in range(4)]
            return (a==(0,0,0) and all(193<=v<=198 for v in b) and min(c)>=253
                    and d[0]>200 and d[1:]==(0,0))
        t.wait_pixels(check,'PQ ramp and red')
        show(1,t.XR24,[0x123456]*4)
        t.wait_pixels(lambda f: t.px(f[2],16,0,0)==(18,52,86),'return to SDR')
        s.close()
    finally:
        os.close(fd)
        p.terminate()
        log=p.communicate(timeout=5)[1]
    if args and b'gpu canvas active' not in log:
        print('GL SKIP, CPU fallback')
    else:
        print('PQ10 fallback PASS',args or 'CPU')
if __name__=='__main__':
    run([])
    run(['--gpu'])
