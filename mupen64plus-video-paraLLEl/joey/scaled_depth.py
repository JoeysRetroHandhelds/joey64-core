"""Generate scaled depth programs. Same tools as exact_depth.py."""
from concurrent.futures import ThreadPoolExecutor
import json
import subprocess
import sys
import tempfile
from pathlib import Path
from exact_depth import here, maps, numbers, shaders, specialize, tools

scaled = json.loads((here / 'scaled_depth.json').read_text())
assert len(scaled) == len(maps)
# The scaled table holds state combinations, independent of game or resolution.
# For rectangular and intermediate scales the rasterizer never groups samples.
# One column a storage layout, in the order of ExactDepth's scaled variants: no 8-bit storage, no 16-bit storage, small
# types, write marks merged over a subgroup, samples stored in planes, register-cut blender, rectangular scales too.
layouts = [(0, 0, 1, 0, 0, 0, True), (1, 1, 1, 0, 0, 10, True), (1, 1, 1, 1, 0, 10, True),
           (0, 0, 1, 1, 0, 0, False), (1, 0, 0, 1, 0, 0, False), (1, 0, 0, 1, 1, 10, False)]


def compile_one(job, tight=False):
    name, entry, layout, snap, any_scale = job
    no8, no16, small, subgroup, planes, strip_mode, _ = layout
    flags = [f'-DNO_STORAGE_8BIT={no8}', f'-DNO_STORAGE_16BIT={no16}', f'-DSMALL_TYPES={small}',
             f'-DSUBGROUP={subgroup}', '-DDEBUG_ENABLE=0', f'-DSNAP={int(snap)}', f'-DFINE_DITHER={1 - no16}']
    if planes:
        flags.append('-DSAMPLE_MAJOR=1')
    if any_scale:
        flags.append('-DSCALE_ANY=1')
    # Strip 10 is the register-cut blender on 610 and 613. Keep the width
    # dynamic, but omit the other blender and all diagnostic paths from the binary.
    code = specialize(entry, 0, True, tight)
    strip = b'const int JOEY_STRIP = MAX_WIDTH_AND_STRIP >> 16;'
    assert code.count(strip) == 1
    code = code.replace(strip, b'const int JOEY_STRIP = %d;' % strip_mode)
    path = directory / (name + '.spv')
    subprocess.run([tools / 'glslc', '--target-env=vulkan1.1', '-O', '-fshader-stage=compute',
                    '-I' + str(shaders), *flags, '-', '-o', path], input=code, check=True)
    subprocess.run([tools / 'spirv-val', '--target-env', 'vulkan1.1', path], check=True)
    return name, path.read_bytes()


def pack(data):
    js = ("const z=require('zlib'),c=z.constants;process.stdout.write(z.zstdCompressSync(require('fs').readFileSync(0),"
          "{params:{[c.ZSTD_c_compressionLevel]:19,[c.ZSTD_c_windowLog]:23,[c.ZSTD_c_enableLongDistanceMatching]:1}}))")
    return subprocess.check_output(['node', '-e', js], input=data)


def build(out):
    jobs = []
    for i, (snap, *entry) in enumerate(scaled):
        for v, layout in enumerate(layouts):
            # Samples in planes are never drawn in groups: those states come ungrouped there.
            jobs.append((f'scaled_{i}_{v}', entry, layout, snap and not layout[4], False))
            if not snap and layout[6]:
                jobs.append((f'rect_{i}_{v}', entry, layout, False, True))
    records = {}
    with ThreadPoolExecutor(4) as pool:
        programs = dict(pool.map(compile_one, jobs))
    # A column's programs are much alike: packed together they take half the space. A device unpacks its own column.
    for kind, columns in [('scaled', len(layouts)), ('rect', sum(layout[6] for layout in layouts))]:
        modules = []
        for v in range(columns):
            whole = bytearray()
            for i in range(len(scaled)):
                code = programs.get(f'{kind}_{i}_{v}')
                if code:
                    records[f'{kind}_{i}_{v}'] = '{%d,%d}' % (len(whole), len(code))
                    whole += code
            data = pack(bytes(whole))
            print(f'static const uint8_t {kind}_column_{v}[] = {{', file=out)
            for j in range(0, len(data), 48):
                print(','.join(map(str, data[j:j+48])) + ',', file=out)
            print('};', file=out)
            modules.append('{%s_column_%d, sizeof(%s_column_%d), %d}' % (kind, v, kind, v, len(whole)))
        print(f'static const DepthModule {kind}_columns[] = {{' + ','.join(modules) + '};', file=out)
    print('static const ScaledDepthMap scaled_depth[] = {', file=out)
    for i, (snap, fmt, alias, slots, modes) in enumerate(scaled):
        words = [0] * 44
        mask = 0
        for index, state in slots:
            assert 0 <= index < 11 and not mask & (1 << index) and len(state) == 4 and state[3] < 65536
            mask |= 1 << index
            words[4*index:4*index+4] = state
        modules = ','.join(records[f'scaled_{i}_{v}'] for v in range(len(layouts)))
        rect = '' if snap else ','.join(records[f'rect_{i}_{v}'] for v, layout in enumerate(layouts) if layout[6])
        print('{%d,%d,%d,%d,{%s},{%s},{%s},%s},' % (fmt, alias, sum(1 << m for m in modes), mask,
              numbers(words), modules, rect, str(snap).lower()), file=out)
    print('};', file=out)
    print(len(jobs), 'validated programs')


def build_tight(out):
    # Whole scales, interleaved storage and subgroup write marks. The stride
    # can change when a tighter binning pipeline becomes ready during play.
    column = bytearray()
    rows = []
    for i, (snap, fmt, alias, slots, modes) in enumerate(json.loads((here / 'tight_depth.json').read_text())):
        assert set(modes) <= {0, 1, 2} and (0 in modes) == bool(slots)
        entry = [fmt, alias, slots, modes]
        _, code = compile_one((f'tight_{i}', entry, layouts[4], snap, False), tight=True)
        words = [0] * 44
        mask = 0
        for index, state in slots:
            assert 0 <= index < 11 and not mask & (1 << index) and len(state) == 4 and state[3] < 65536
            mask |= 1 << index
            words[4*index:4*index+4] = state
        rows.append('{%d,%d,%d,%d,{%s},{%d,%d},%s},' % (
            fmt, alias, sum(1 << m for m in modes), mask, numbers(words), len(column), len(code), str(snap).lower()))
        column.extend(code)
    data = pack(bytes(column))
    print('static const uint8_t tight_column[] = {', file=out)
    for pos in range(0, len(data), 48):
        print(','.join(map(str, data[pos:pos+48])) + ',', file=out)
    print('};', file=out)
    print('static const DepthModule tight_module = {tight_column, sizeof(tight_column), %d};' % len(column), file=out)
    print('static const TightDepthMap tight_depth[] = {', *rows, '};', sep='\n', file=out)
    print(len(rows), 'validated programs,', len(data), 'packed bytes')


# Pass --tight after the shader tools directory to regenerate just the tight column.
with tempfile.TemporaryDirectory() as tmp:
    directory = Path(tmp)
    tight = '--tight' in sys.argv[2:]
    filename = 'tight_depth.inc' if tight else 'scaled_depth.inc'
    with (directory / filename).open('w', newline='\n') as out:
        print('// Generated by scaled_depth.py' + (' --tight' if tight else ''), file=out)
        (build_tight if tight else build)(out)
    (here / filename).write_bytes((directory / filename).read_bytes())
