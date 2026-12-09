from pathlib import Path
import shutil

root = Path('.repro/assets/batch')
if root.exists():
    shutil.rmtree(root)
obj_dir = root / 'obj'
bvh_dir = root / 'bvh'
amf_dir = root / 'amf'
for d in (obj_dir, bvh_dir, amf_dir):
    d.mkdir(parents=True)

box = Path('test/models/OBJ/box.obj').read_text()
tiny_bvh = Path('.repro/assets/tiny.bvh').read_text()
amf = Path('test/models/AMF/test1.amf').read_text()

for i in range(1, 10001):
    (obj_dir / f'asset_{i:05d}.obj').write_text(box)
    bvh = tiny_bvh.replace('ROOT Root', f'ROOT Root_{i:05d}', 1)
    (bvh_dir / f'asset_{i:05d}.bvh').write_text(bvh)
    (amf_dir / f'asset_{i:05d}.amf').write_text(amf.replace('<amf>', f'<amf id="{i}">', 1))

grid_lines = ['o Grid', 'v 0 0 0']
size = 500
for y in range(size + 1):
    for x in range(size + 1):
        if x == 0 and y == 0:
            continue
        grid_lines.append(f'v {x / size:.6f} {y / size:.6f} 0.0')
for y in range(size):
    for x in range(size):
        a = y * (size + 1) + x + 1
        b = a + 1
        c = a + (size + 1) + 1
        d = a + (size + 1)
        grid_lines.append(f'f {a} {b} {c} {d}')
Path('.repro/assets/large_grid.obj').write_text('\n'.join(grid_lines) + '\n')
print('generated 10000 assets each for obj/bvh/amf and large_grid.obj')
