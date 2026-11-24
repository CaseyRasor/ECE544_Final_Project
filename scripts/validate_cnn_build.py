"""Record/verify timing acceptance and the exact bitstream/source revision."""
import argparse
import hashlib
import json
from pathlib import Path

p=argparse.ArgumentParser()
p.add_argument('root',type=Path)
p.add_argument('--record',nargs=2,type=float,metavar=('SETUP_NS','HOLD_NS'))
a=p.parse_args()
root=a.root
out=root/'build/system'
marker=out/'timing_accepted.json'
paths=[out/'cnn_system.runs/impl_1/mbc_wb_nexys4DDR.bit',out/'cnn_system.xsa']
for folder in ('hdl','constraints','Verilog-MobileNet/rtl'):
    paths.extend(v for v in (root/folder).rglob('*') if v.suffix in ('.sv','.v','.vh','.mem','.xdc'))
hashes={str(v.relative_to(root)).replace('\\','/'):hashlib.sha256(v.read_bytes()).hexdigest() for v in paths}
if a.record:
    if min(a.record)<0: raise RuntimeError('Timing failed')
    marker.write_text(json.dumps(dict(setup_ns=a.record[0],hold_ns=a.record[1],sha256=hashes),indent=2)+'\n')
    print('CNN_BUILD_ACCEPTED')
else:
    accepted=json.loads(marker.read_text())
    if accepted['sha256']!=hashes: raise RuntimeError('Bitstream, XSA or RTL changed after timing acceptance')
    print('CNN_BUILD_ACCEPTANCE_VERIFIED')
