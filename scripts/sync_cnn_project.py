"""Preserve current project files, then copy the validated integration metadata.

Run only after the isolated combined BD has passed validation/generation.
"""
import json
import os
import shutil
import sys
from pathlib import Path

root = Path(sys.argv[1]).absolute()
source = root / 'build/system_sources'
backup = root / 'build/before_cnn_integration'
backup.mkdir(exist_ok=True)
if not (backup / 'final_project.xpr').exists():
    shutil.copy2(root / 'final_project.xpr', backup / 'final_project.xpr')
    shutil.copytree(root / 'final_project.srcs', backup / 'final_project.srcs')
for pattern in ('*.xci', '*.bd'):
    for path in source.rglob(pattern):
        relative = path.relative_to(source)
        target = root / 'final_project.srcs' / relative
        target.parent.mkdir(parents=True, exist_ok=True)
        data = json.loads(path.read_text())
        output = root / 'final_project.gen' / relative.parent
        if path.suffix == '.xci':
            ip = data['ip_inst']
            ip['gen_directory'] = Path(os.path.relpath(output, target.parent)).as_posix()
            runtime = ip['parameters'].get('runtime_parameters', {})
            if 'OUTPUTDIR' in runtime:
                runtime['OUTPUTDIR'][0]['value'] = ip['gen_directory']
        else:
            data['design']['design_info']['gen_directory'] = Path(os.path.relpath(output, target.parent)).as_posix()
        target.write_text(json.dumps(data, indent=2)+'\n')
