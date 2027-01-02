"""Install pinned, unmodified upstream distributions in two local roots, never globally."""
from pathlib import Path
import json
import os
import subprocess
import sys

def prepare(base):
    base.mkdir(parents=True, exist_ok=True)
    if os.name == 'nt':
        subprocess.run(['npm.cmd','install','--prefix',str(base/'control'),'--save-exact',
                        '--no-fund','--no-audit','--ignore-scripts','node-win-x64@26.15.0'],check=True)
    for name, humanize, semver in [('a', '4.12.1', '7.7.2'), ('b', '4.13.0', '7.7.3')]:
        root = base / name
        root.mkdir(exist_ok=True)
        subprocess.run([sys.executable, '-m', 'pip', 'install', '--disable-pip-version-check',
                        '--only-binary=:all:', '--no-compile', '--no-deps', '--target', str(root),
                        'humanize==' + humanize, 'packaging==25.0', 'Pillow==12.1.1',
                        'crc32c==2.9.post0'], check=True)
        (root / 'package.json').write_text(json.dumps({'name':'rutis-test-'+name,'private':True}))
        subprocess.run(['npm.cmd' if os.name == 'nt' else 'npm', 'install', '--ignore-scripts',
                        '--no-fund', '--no-audit', '--save-exact', 'semver@'+semver, 'ws@8.23.4',
                        '@node-rs/crc32@1.10.6'], cwd=root, check=True)
    subprocess.run([sys.executable, '-m', 'pip', 'install', '--disable-pip-version-check',
                    '--only-binary=:all:', '--no-compile', '--target', str(base/'tools'), 'psutil==7.2.2'], check=True)

if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve())
