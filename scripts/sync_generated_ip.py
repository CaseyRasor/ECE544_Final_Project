"""Populate IP shared-source paths that Vivado re-resolves when reopening a BD."""
import shutil
import sys
from pathlib import Path
root = Path(sys.argv[1])
gen = root/'build/system/cnn_system.gen/sources_1/bd/mbc_wb_embsys/ipshared'
dest = root/'build/system_sources/sources_1/bd/mbc_wb_embsys/ipshared'
shutil.copytree(gen,dest,dirs_exist_ok=True)
