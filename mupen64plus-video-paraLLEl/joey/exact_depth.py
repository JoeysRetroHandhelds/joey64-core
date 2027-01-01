"""Build exact depth programs with NDK shader tools and Node 24.
Run python exact_depth.py [shader-tools directory] [optional SPIR-V directory].
The map order defines the bits in the pipeline warmup cache. Bump its version when changing it.
"""
import json
import re
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

here = Path(__file__).resolve().parent
rdp = here.parent / 'parallel-rdp/parallel-rdp'
shaders = rdp / 'shaders'
tools = Path(sys.argv[1]) if len(sys.argv) > 1 else sorted(
    Path.home().glob('AppData/Local/Android/Sdk/ndk/*/shader-tools/*'))[-1]
maps = json.loads((here / 'exact_depth.json').read_text())
assert len(maps) == 80


def constants(source, values):
    for i, value in enumerate(values):
        def replace(m):
            kind, name = m.groups()
            literal = str(bool(value)).lower() if kind == 'bool' else str(value) + ('u' if kind == 'uint' else '')
            return f'const {kind} {name} = {literal};'
        source = re.sub(r'layout\(constant_id = %d\) const (\w+) (\w+) = [^;]+;' % i, replace, source)
    return source


def vector(word):
    return 'u8x4(%d,%d,%d,%d)' % tuple(struct.pack('<I', word))


def specialize(entry, variant, dynamic=False, tight=False):
    fmt, alias, slots, modes = entry
    values = [8388608, fmt, alias, 8, 8, 992, 1024 | (10 << 16 if variant else 0), int(variant != 2)]
    if dynamic:
        # The renderer supplies the width, strip mode, write mask and scale. Tight passes also set the primitive stride.
        values = values[:5 if tight else 6]
    interface = constants((shaders / 'memory_interfacing.h').read_text(), values)
    main = constants((shaders / 'depth_blend.comp').read_text().replace(
        'local_size_x_id = 3, local_size_y_id = 4', 'local_size_x = 8, local_size_y = 8'), values)
    start = interface.index('void depth_blend(int')
    end = interface.index('\n}', start) + 2
    blend = interface[start:end]
    functions, calls = [], []
    for i, (a, b, flags, fog) in slots:
        literal = (f'DepthBlendState({vector(a)},{vector(b)},{flags}u,'
                   f'u8({fog & 255}),u8({fog >> 8}),u8(0),u8(0))')
        functions.append(blend.replace('void depth_blend(', f'void db{i}(').replace(
            'load_depth_blend_state(blend_state_index)', literal))
        test = '' if len(calls) + 1 == len(slots) else f'if(uint(instance_static_depth_tmem(primitive_index).y)=={i}u)'
        calls.append(test + f'db{i}(x,y,primitive_index,shaded);')
    interface = interface[:start] + '\n'.join(functions) + interface[end:]
    main = main.replace('depth_blend(x, y, primitive_index, shaded);', '{' + ('else '.join(calls) or '{}') + '}')
    for mode, bit in [(1, 'FILL'), (2, 'COPY')]:
        if mode not in modes:
            main = main.replace(f'if ((coverage & COVERAGE_{bit}_BIT) != 0)', 'if (false)')
    if not slots:
        main = main.replace('                    ShadedData shaded;', '                    continue; ShadedData shaded;')
    code = main.replace('#include "memory_interfacing.h"', interface)
    expected = ['5', '6', '7'] if tight else ['6', '7'] if dynamic else []
    assert sorted(re.findall(r'constant_id = (\d+)', code)) == expected
    return code.encode()


def numbers(values):
    return ','.join(f'{v}u' for v in values)


def build(out, directory):
    rows = []
    for rank, entry in enumerate(maps):
        fmt, alias, slots, modes = entry
        words = [0] * 44
        mask = 0
        for i, state in slots:
            assert 0 <= i < 11 and not mask & (1 << i) and len(state) == 4 and state[3] < 65536
            words[4*i:4*i+4] = state
            mask |= 1 << i
        modules = []
        for variant in range(3):
            wide = int(variant != 0)
            dest = directory / f'{rank+1}-{variant}.spv'
            subprocess.run([tools / 'glslc', '--target-env=vulkan1.1', '-fshader-stage=compute', '-O',
                            '-I' + str(shaders), '-DSMALL_TYPES=1', '-DSUBGROUP=0',
                            f'-DNO_STORAGE_8BIT={wide}', f'-DNO_STORAGE_16BIT={wide}', '-', '-o', dest],
                           input=specialize(entry, variant), check=True)
            subprocess.run([tools / 'spirv-val', '--target-env', 'vulkan1.1', dest], check=True)
            data = dest.read_bytes()
            js = ("const z=require('zlib');process.stdout.write(z.zstdCompressSync(require('fs').readFileSync(0),"
                  "{params:{[z.constants.ZSTD_c_compressionLevel]:19}}))")
            packed = subprocess.check_output(['node', '-e', js], input=data)
            name = f'depth_{rank+1}_{variant}'
            print(f'static const uint8_t {name}[] = {{', file=out)
            for j in range(0, len(packed), 48):
                print(','.join(map(str, packed[j:j+48])) + ',', file=out)
            print('};', file=out)
            modules.append('{%s, sizeof(%s), %d}' % (name, name, len(data)))
        rows.append('{%d,%d,%d,%d,{%s},{%s}},' % (fmt, alias, sum(1 << m for m in modes), mask,
                                                  numbers(words), ','.join(modules)))
    print('static const DepthMap depth_maps[] = {', *rows, '};', sep='\n', file=out)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(sys.argv[2]) if len(sys.argv) > 2 else Path(tmp)
        directory.mkdir(exist_ok=True)
        with (here / 'exact_depth.inc').open('w', newline='\n') as out:
            print('// Generated by exact_depth.py', file=out)
            build(out, directory)
