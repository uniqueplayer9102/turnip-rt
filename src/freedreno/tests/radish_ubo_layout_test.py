"""Real compiler host test; no GPU claims. AI-generated."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import sys

def main():
    p=argparse.ArgumentParser()
    p.add_argument('--test', required=True)
    a=p.parse_args()
    with tempfile.TemporaryDirectory(prefix='radish-ubo-') as d:
        for layout in (140,430):
            shader=Path(d)/f'{layout}.spv'
            subprocess.run(['glslangValidator','-V','--target-env','vulkan1.1',
                            f'-DUBO_LAYOUT=std{layout}',str(Path(__file__).with_name('radish_ubo_layout.comp')),
                            '-o',str(shader)],check=True)
            subprocess.run([a.test,str(shader),str(layout)],check=True)
    return 0
if __name__=='__main__': sys.exit(main())
