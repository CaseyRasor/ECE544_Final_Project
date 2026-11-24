"""Run with Vitis: vitis -s scripts/build_cnn_freertos.py.

CNN_XSA selects the hardware export; CNN_VITIS_WORKSPACE overrides
build/vitis_cnn_test. Generate fixtures with compile_hardware.py first.
"""
import os
from pathlib import Path
import vitis

root = Path(os.path.abspath(__file__)).parents[1]
xsa = Path(os.environ.get('CNN_XSA', str(root/'build/system/cnn_system.xsa')))
if not xsa.exists():
    raise RuntimeError('Build timing-accepted CNN hardware first: missing '+str(xsa))
client = vitis.create_client()
workspace=Path(os.environ.get('CNN_VITIS_WORKSPACE',str(root/'build/vitis_cnn_test')))
try:
    client.set_workspace(str(workspace))
    if (workspace/'cnn_platform/vitis-comp.json').exists():
        platform=client.get_component(name='cnn_platform')
        platform.update_hw(hw_design=str(xsa))
    else:
        platform = client.create_platform_component(name='cnn_platform',hw_design=str(xsa),
            cpu='microblaze_0',os='freertos',domain_name='cnn_freertos')
    platform.build()
    if (workspace/'cnn_test/vitis-comp.json').exists():
        import shutil
        app=client.get_component(name='cnn_test')
        shutil.copy2(root/'sw/apps/test_mbwb_cnn_freertos.c',workspace/'cnn_test/src')
        for name in ('MBWB_CNN.h','MBWB_HW.h'):
            shutil.copy2(root/'sw/mbc_wb_drivers/include'/name,workspace/'cnn_test/src')
        shutil.copy2(root/'Verilog-MobileNet/build/fixtures/cnn_test_images.h',workspace/'cnn_test/src')
    else:
        app = client.create_app_component(name='cnn_test',platform=client.find_platform_in_repos('cnn_platform'),
            domain='cnn_freertos',template='empty_application')
        app.import_files(from_loc=str(root/'sw/apps'),files=['test_mbwb_cnn_freertos.c'],dest_dir_in_cmp='src')
        app.import_files(from_loc=str(root/'sw/mbc_wb_drivers/include'),
            files=['MBWB_CNN.h','MBWB_HW.h'],dest_dir_in_cmp='src')
        app.import_files(from_loc=str(root/'Verilog-MobileNet/build/fixtures'),
            files=['cnn_test_images.h'],dest_dir_in_cmp='src')
    app.build()
finally:
    vitis.dispose()
