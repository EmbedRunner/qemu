#!/usr/bin/env python3
"""Frame-level FlexCAN fault confinement, isolation, reset and migration."""
import contextlib
import os
from pathlib import Path
import runpy
import tempfile
ROOT = Path(__file__).resolve().parents[3]
E = runpy.run_path(str(ROOT/'tests/embedrunner/imx6-src/timer-migration.py'))['Engine']
BINARY = os.environ.get('DGL_QEMU', str(ROOT/'build/qemu-build/qemu-system-aarch64'))

def fault(e, channel, mode):
    e.qmp('qom-set', {'path':f'/machine/soc/flexcan{channel+1}', 'property':'tx-fault', 'value':mode})

def setup(e, c):
    e.write(c,0xd890000f); e.write(c,0x5980000f); e.write(c,0x5ba0000f)
    e.write(c+4, (1<<6)|(1<<14)|(1<<15)|(1<<27)) # manual recovery, error IRQs
    for i in range(16): e.write(c+0x80+16*i,0)
    e.write(c,0x49a2000f)

def tx(e,c):
    e.write(c+0x90,0x08000000);e.write(c+0x94,0x321<<18)
    e.write(c+0x98,0x12345678);e.write(c+0x9c,0x90abcdef)
    e.write(c+0x30,0xffffffff); e.write(c+0x90,0x0c080000)

def tick(e,n):
    for _ in range(n): e.step(1_000_000)

def count(e,ch):
    return e.qmp('qom-get',{'path':'/machine/can-peer' if ch else '/machine/can1-peer','property':'received'})

def main():
  for ch in (0,1):
    c=0x2090000+ch*0x4000
    with tempfile.TemporaryDirectory(dir='/tmp') as tmp, contextlib.ExitStack() as stack:
      w=Path(tmp);e=E(stack,BINARY,'dgl-imx6-gpio-test',w,'source')
      e.write(0x20b0004,1<<31)
      setup(e,c)
      fault(e,ch,'ack');tx(e,c)
      assert e.read(c+0x1c)==8 and not(e.read(c+0x30)&2)
      esr=e.read(c+0x20);assert esr&(1<<13) and esr&2
      assert not(e.read(c+0x20)&(1<<13)), 'error cause must clear on read'
      e.write(c+0x20,0xffffffff)
      assert not(e.read(c+0x20)&2), 'IRQ must be W1C'
      tick(e,40)
      assert e.read(c+0x1c)==128 and e.read(c+0x20)&0x30==0x10
      assert count(e,ch)==count(e,1-ch)==0
      # Pending ACK loss survives migration without fabricating TX completion.
      e.qmp('migrate',{'uri':'file:'+str(w/'migration')})
      e.wait('query-migrate',lambda x:x.get('status')=='completed')
      d=E(stack,BINARY,'dgl-imx6-gpio-test',w,'dest',incoming=True)
      d.wait('query-status',lambda x:x.get('status') in ('paused','running'))
      d.qt('clock_set 40000000');tick(d,2)
      assert d.read(c+0x1c)==128
      fault(d,ch,'bit0');tick(d,16)
      assert d.read(c+0x20)&0x30==0x20 and d.read(c+0x1c)==0
      before=count(d,ch);fault(d,ch,'none');tick(d,100)
      assert count(d,ch)==before and d.read(c+0x20)&0x30==0x20
      # Normal software reset/configuration clears bus-off and permits traffic.
      setup(d,c);tx(d,c)
      assert d.read(c+0x30)&2 and count(d,ch)==before+1
      assert not(d.read(c+0x20)&0x30) and d.read(c+0x1c)==0
      # Abort stops a pending failure, including after the fault is removed.
      fault(d,ch,'ack');tx(d,c);d.write(c+0x90,0x09000000)
      fault(d,ch,'none');tick(d,4);assert count(d,ch)==before+1
      # Frozen ECR updates must be reflected in confinement immediately.
      d.write(c,d.read(c)|(1<<28))
      d.write(c+0x1c,128);assert d.read(c+0x20)&0x30==0x10
      d.write(c+0x1c,0);assert not(d.read(c+0x20)&0x30)
      # FIFO/filter memory can contain CODE-looking values; never transmit it.
      setup(d,c);d.write(c,d.read(c)|(1<<28));d.write(c,d.read(c)|(1<<29))
      d.write(c+0x80+6*16,0x0c000000)
      d.write(c,d.read(c)&~(1<<28));before_fifo=count(d,ch);tick(d,4)
      assert count(d,ch)==before_fifo and d.read(c+0x80+6*16)==0x0c000000
      # Internal loopback is independent of the external peer and fault input.
      setup(d,c);d.write(c,d.read(c)|(1<<28));d.write(c+4,d.read(c+4)|(1<<12))
      d.write(c,(d.read(c)&~((1<<28)|(1<<17))))
      d.write(c+0x80,0x04000000);fault(d,ch,'bit0');tx(d,c)
      assert d.read(c+0x30)&3==3 and count(d,ch)==before_fifo
      fault(d,ch,'none')
      # Automatic recovery is bounded by idle-bit approximation.
      setup(d,c);fault(d,ch,'bit0');tx(d,c);tick(d,31)
      assert d.read(c+0x20)&0x30==0x20
      tick(d,10);fault(d,ch,'none');d.write(c+4,d.read(c+4)&~(1<<6))
      tick(d,5);assert not(d.read(c+0x20)&0x30)
      before=count(d,ch)-1
      # Warm reset clears confinement, timers and controller mailbox state.
      d.qmp('system_reset'); assert d.read(c+0x1c)==0
      assert not(d.read(c+0x20)&0x30)
      tick(d,10);assert count(d,ch)==before+1
      print(f'PASS CAN{ch+1}: ACK passive plateau, ESR, bus-off, isolation, abort, reset, migration')
def listen_only():
  with tempfile.TemporaryDirectory(dir='/tmp') as tmp, contextlib.ExitStack() as stack:
    w=Path(tmp);wrapper=w/'qemu'
    wrapper.write_text('#!/usr/bin/env python3\nimport os,sys\nbinary='+repr(BINARY)+'\nos.execv(binary,[binary,"-object","can-bus,id=bus",*sys.argv[1:]])\n')
    wrapper.chmod(0o755)
    e=E(stack,str(wrapper),'sabrelite,canbus0=bus,canbus1=bus',w,'source')
    a,b=0x2090000,0x2094000
    setup(e,a);setup(e,b)
    e.write(b,e.read(b)|(1<<28));e.write(b+4,e.read(b+4)|(1<<3));e.write(b,e.read(b)&~(1<<28))
    e.write(b+0x80,0x04000000)
    tx(e,a);tick(e,20)
    assert e.read(a+0x1c)==128 and not(e.read(a+0x30)&2)
    # Switching the peer to normal mode supplies ACK on the next retry.
    e.write(b,e.read(b)|(1<<28));e.write(b+4,e.read(b+4)&~(1<<3));e.write(b,e.read(b)&~(1<<28))
    tick(e,1);assert e.read(a+0x30)&2 and e.read(a+0x1c)==127
    print('PASS listen-only peer cannot ACK; active peer completes pending TX')
if __name__=='__main__':
    main()
    listen_only()
