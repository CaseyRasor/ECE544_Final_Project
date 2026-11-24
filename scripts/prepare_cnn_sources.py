"""Copy/rebase Xilinx IP metadata for an isolated, space-free build root."""
import json
import shutil
import sys
from pathlib import Path

root = Path(sys.argv[1]).absolute()
dest = root / 'build/system_sources'
shutil.copytree(root / 'final_project.srcs', dest, dirs_exist_ok=True)
gen = root / 'build/system/cnn_system.gen'
for path in dest.rglob('*.xci'):
    data = json.loads(path.read_text())
    data['ip_inst']['gen_directory'] = (gen / path.parent.relative_to(dest)).as_posix()
    runtime = data['ip_inst']['parameters'].get('runtime_parameters', {})
    if 'OUTPUTDIR' in runtime:
        runtime['OUTPUTDIR'][0]['value'] = data['ip_inst']['gen_directory']
    path.write_text(json.dumps(data, indent=2)+'\n')
for path in dest.rglob('*.bd'):
    data = json.loads(path.read_text())
    data['design']['design_info']['gen_directory'] = (gen / path.parent.relative_to(dest)).as_posix()
    components = data['design'].get('components', {})
    if 'axi_uartlite_0' in components:
        components['axi_uartlite_0'].setdefault('parameters', {})['UARTLITE_BOARD_INTERFACE'] = {'value': 'Custom'}
    path.write_text(json.dumps(data, indent=2)+'\n')
