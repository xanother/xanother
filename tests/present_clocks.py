# SPDX-License-Identifier: MIT
"""Observe actual PresentNotifyMSC completions on two Xx12 windows."""
import ctypes as c
import struct
import time

def check_clocks(display):
    x = c.CDLL("libxcb.so.1")
    p = c.CDLL("libxcb-present.so.0")
    libc = c.CDLL(None)
    ptr, u32, u64 = c.c_void_p, c.c_uint32, c.c_uint64
    class Iter(c.Structure):
        _fields_ = [("data",ptr),("rem",c.c_int),("index",c.c_int)]
    def bind(lib, name, result, *args):
        f = getattr(lib,"xcb_"+name)
        f.restype, f.argtypes = result, args
        return f
    connect = bind(x,"connect",ptr,c.c_char_p,ptr)
    setup = bind(x,"get_setup",ptr,ptr)
    roots = bind(x,"setup_roots_iterator",Iter,ptr)
    new = bind(x,"generate_id",u32,ptr)
    create = bind(x,"create_window",u32,ptr,c.c_uint8,u32,u32,c.c_int16,c.c_int16,
                  c.c_uint16,c.c_uint16,c.c_uint16,c.c_uint16,u32,u32,ptr)
    show = bind(x,"map_window",u32,ptr,u32)
    select = bind(p,"present_select_input",u32,ptr,u32,u32,u32)
    notify = bind(p,"present_notify_msc",u32,ptr,u32,u32,u64,u64,u64)
    poll = bind(x,"poll_for_event",ptr,ptr)
    flush = bind(x,"flush",c.c_int,ptr)
    disconnect = bind(x,"disconnect",None,ptr)
    conn = connect(display.encode(),None)
    try:
        assert not bind(x,"connection_has_error",c.c_int,ptr)(conn)
        root = u32.from_address(roots(setup(conn)).data).value
        wins = [new(conn),new(conn)]
        for win,pos in zip(wins,(50,3500)):
            create(conn,0,win,root,pos,50,100,100,0,1,0,0,None)
            show(conn,win)
            select(conn,new(conn),win,2)
        def pair(targets):
            for win, target in zip(wins,targets):
                notify(conn,win,win,target,0,0)
            flush(conn)
            result = {}
            end = time.monotonic()+3
            while len(result)<2 and time.monotonic()<end:
                event = poll(conn)
                if not event:
                    time.sleep(.001)
                    continue
                try:
                    kind = c.c_uint8.from_address(event).value & 127
                    assert kind, c.string_at(event,32).hex()
                    if kind != 35 or c.c_uint16.from_address(event+8).value!=1:
                        continue
                    # XCB inserts full_sequence at byte 32 in generic events.
                    win = u32.from_address(event+16).value
                    ust = u64.from_address(event+24).value
                    msc = struct.unpack("=Q",c.string_at(event+36,8))[0]
                    result[win] = (ust,msc)
                finally:
                    libc.free(ptr(event))
            assert len(result)==2, result
            return [result[w] for w in wins]
        start = pair([0,0])
        finish = pair([msc+60 for _,msc in start])
        for (t,m),(t2,m2),hz in zip(start,finish,(165,200)):
            assert m2-m>=60 and t2>t,(start,finish)
            rate = (m2-m)*1e6/(t2-t)
            print(f"Present {hz} Hz, {m2-m} cycles, measured clock {rate:.2f} Hz")
            assert abs(rate-hz) < 1,rate
    finally:
        disconnect(conn)
