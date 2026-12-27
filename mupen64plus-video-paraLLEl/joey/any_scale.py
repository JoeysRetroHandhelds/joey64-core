# any_scale.py: builds parallel-rdp/shaders/any_scale.inc, the modules drawn with when the upscale isn't 1, 2, 4 or 8
# (3x, 5x, 6x, and steps with one factor across and another down). Each is a module of slangmosh.hpp or
# slangmosh_texpack.hpp compiled again with SCALE_ANY=1 (shaders/scale_math.h); sample_bank.hpp swaps them in as the
# banks are made, so 1x, 2x, 4x and 8x keep the banks' own modules. The bindings are the replaced module's; only the
# specialization constants' meaning differs (Renderer's scale code).
#
# Run it after either bank is regenerated. Usage: python any_scale.py [--exact] [ndk shader-tools dir]
#   --exact  integer division everywhere, for a check build: with N64_SCALE_ANY=1 its 2x, 4x and 8x are the banks' own
#            to the bit, so a difference is a mistake here and not float rounding. Not for release.
# Joey64 is GPL-3.0-or-later.
import glob, json, os, re, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
SHADERS = os.path.join(HERE, '..', 'parallel-rdp', 'parallel-rdp', 'shaders')
sdk = os.environ.get('ANDROID_HOME') or os.path.expanduser('~/AppData/Local/Android/Sdk')
EXACT = '--exact' in sys.argv
args = [a for a in sys.argv[1:] if a != '--exact']
TOOLS = args[0] if args else sorted(glob.glob(os.path.join(sdk, 'ndk', '*', 'shader-tools', '*')))[-1]
STAGES = {'.comp': 'compute', '.vert': 'vertex', '.frag': 'fragment'}
paths = {s['name']: s['path'] for s in json.load(open(os.path.join(SHADERS, 'slangmosh.json')))['shaders']}
paths['vi_scale_one'] = os.path.join(HERE, 'vi_scale_one.frag')
TOKEN = re.compile(r'if \(((?:resolver\("\w+", "\w+"\) == \d(?:\s*&&\s*)?)+)\)|\belse\b|\{|\}|'
                   r'this->(\w+)(?:\[(\d+)\])? = device\.request_(?:program|shader)\((?:texpack_)?spirv_bank \+ (\d+), (\d+)')

def modules(header):
    """(program, word offset, bytes, defines) of each module the header's constructor requests."""
    text = open(os.path.join(SHADERS, header)).read()
    out, stack, pending, closed = [], [], None, None
    for m in TOKEN.finditer(text, text.index('const Resolver &resolver)')):
        t = m.group(0)
        if t.startswith('if'):
            pending = {d: int(v) for d, v in re.findall(r'resolver\("\w+", "(\w+)"\) == (\d)', m.group(1))}
        elif t == 'else':
            (d, v), = closed.items()
            pending = {d: 1 - v}
        elif t == '{':
            stack.append(pending or {})
            pending = None
        elif t == '}':
            if not stack:
                break
            closed = stack.pop()
        else:
            defines = {}
            for c in stack:
                defines.update(c)
            out.append((m.group(2), int(m.group(4)), int(m.group(5)), defines))
    return out

def compile_module(job):
    name, defines, any_scale, out = job
    d = dict(defines)
    if d.get('NO_STORAGE_8BIT') == 1:
        d.setdefault('SMALL_TYPES', 0)
    if any_scale:
        d['SCALE_ANY'] = 1
        if EXACT:
            d['SCALE_EXACT'] = 1
    path = paths[name]
    subprocess.check_call([os.path.join(TOOLS, 'glslc'), '--target-env=vulkan1.1', '-O',
                           '-fshader-stage=' + STAGES[os.path.splitext(path)[1]]] +
                          ['-D%s=%d' % kv for kv in sorted(d.items())] + ['-I', SHADERS, os.path.join(SHADERS, path), '-o', out])
    subprocess.check_call([os.path.join(TOOLS, 'spirv-val'), '--target-env', 'vulkan1.1', out])
    return open(out, 'rb').read()

# Programs rdp_device.cpp puts in the bank's place on some GPUs (small_arith_shaders.py, texel_data_shaders.py).
NS = {'NO_STORAGE_8BIT': 1, 'NO_STORAGE_16BIT': 1}
EXTRA = [('SmallRasterizer', 'rasterizer', dict(NS, SMALL_TYPES=1)),
         ('SmallDepthBlend0', 'depth_blend', dict(NS, SMALL_TYPES=1, SUBGROUP=0)),
         ('SmallDepthBlend1', 'depth_blend', dict(NS, SMALL_TYPES=1, SUBGROUP=1)),
         ('TexelRasterizer0', 'rasterizer', dict(NS, TB=1, TB_TMEM=1, SMALL_TYPES=0)),
         ('TexelRasterizer1', 'rasterizer', dict(NS, TB=1, TB_TMEM=1, SMALL_TYPES=1))]
# The hidden-tile binning programs (tile_hide_shaders.py), in its order: th_binning_sg<n>_ns<n>.
EXTRA += [('HideBinning%d%d' % (sg, ns), 'tile_binning_combined',
           dict(TILE_HIDE=1, SUBGROUP=sg, UBERSHADER=0, SMALL_TYPES=0, DEBUG_ENABLE=0, NO_STORAGE_8BIT=ns, NO_STORAGE_16BIT=ns))
          for sg in (0, 1) for ns in (0, 1)]

# The binning that leaves early for a group no primitive touches (JOEY_LEAN), without and with the hidden tiles:
# lean_binning_h<n>_sg<n>_ns<n>.
EXTRA += [('LeanBinning%d%d%d' % (h, sg, ns), 'tile_binning_combined',
           dict(TILE_HIDE=h, JOEY_LEAN=1, SUBGROUP=sg, UBERSHADER=0, SMALL_TYPES=0, DEBUG_ENABLE=0, NO_STORAGE_8BIT=ns, NO_STORAGE_16BIT=ns))
          for h in (0, 1) for sg in (0, 1) for ns in (0, 1)]

# The same with the painted-over tiles too (N64_RDP_TILE_COVER_AT): cover_binning_sg<n>_ns<n>.
EXTRA += [('CoverBinning%d%d' % (sg, ns), 'tile_binning_combined',
           dict(TILE_HIDE=1, TILE_COVER=1, JOEY_LEAN=1, SUBGROUP=sg, UBERSHADER=0, SMALL_TYPES=0, DEBUG_ENABLE=0, NO_STORAGE_8BIT=ns, NO_STORAGE_16BIT=ns))
          for sg in (0, 1) for ns in (0, 1)]

# The rasterizer for whole states of native-resolution primitives (GROUP_NATIVE), one for each rasterizer a session can have.
EXTRA += [('GroupRasterizer%d' % i, 'rasterizer', dict(d, GROUP_NATIVE=1))
          for i, d in enumerate((dict(NO_STORAGE_8BIT=0, SMALL_TYPES=0), dict(NO_STORAGE_8BIT=0, SMALL_TYPES=1),
                                 dict(NO_STORAGE_8BIT=1, NO_STORAGE_16BIT=0), dict(NO_STORAGE_8BIT=1, NO_STORAGE_16BIT=1),
                                 dict(NS, SMALL_TYPES=1), dict(NS, TB=1, TB_TMEM=1, SMALL_TYPES=0),
                                 dict(NS, TB=1, TB_TMEM=1, SMALL_TYPES=1)))]

# The scale pass with the weave and the dither filter (vi_scale_one_shaders.py).
EXTRA += [('ViScaleOne', 'vi_scale_one', {})]

entries, blobs = [], []
with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(os.cpu_count()) as pool:
    for header, bank in (('slangmosh.hpp', 'spirv_bank'), ('slangmosh_texpack.hpp', 'texpack_spirv_bank')):
        jobs = []
        found = modules(header)
        for i, (name, _, _, defines) in enumerate(found):
            d = dict(defines)
            if bank == 'texpack_spirv_bank':
                d['TEXPACK'] = 1
                if name.endswith('_img'):
                    d['TEXPACK_IMAGE'] = 1
                name = name.replace('_img', '')
            jobs += [(name, d, a, os.path.join(tmp, '%s%d_%d.spv' % (bank, i, a))) for a in (0, 1)]
        built = list(pool.map(compile_module, jobs))
        swapped = {}
        for i, (name, offset, size, _) in enumerate(found):
            plain, scaled = built[2 * i], built[2 * i + 1]
            if plain == scaled:
                continue  # doesn't use the scale
            if scaled not in blobs:
                blobs.append(scaled)
            entries.append((bank, offset, size, blobs.index(scaled)))
            swapped[name] = swapped.get(name, 0) + 1
        print(header, len(found), 'modules, swapped:', swapped)
    extra = []
    for data in pool.map(compile_module, [(n, d, 1, os.path.join(tmp, name + '.spv')) for name, n, d in EXTRA]):
        if data not in blobs:
            blobs.append(data)
        extra.append(blobs.index(data))

# One zstd frame for all of them (10 MB of modules much like each other become 2 MB), unpacked when a session first
# needs them (sample_bank.hpp). Node's zlib has zstd; Python's got it only in 3.14.
PACK = ("const z=require('zlib'),c=z.constants;process.stdout.write(z.zstdCompressSync(require('fs').readFileSync(0),"
        "{params:{[c.ZSTD_c_compressionLevel]:19,[c.ZSTD_c_windowLog]:24}}))")
raw = b''.join(blobs)
packed = subprocess.run(['node', '-e', PACK], input=raw, stdout=subprocess.PIPE, check=True).stdout
size = len(packed)
packed += bytes(-size % 4)
starts = [sum(len(b) for b in blobs[:i]) // 4 for i in range(len(blobs))]
with open(os.path.join(SHADERS, 'any_scale.inc'), 'w', newline='\n') as out:
    out.write('// Generated by joey/any_scale.py. Rebuild when either shader bank changes.\n')
    out.write('static const size_t any_packed_size = %d, any_size = %d;\n' % (size, len(raw)))
    out.write('static const uint32_t any_packed[] = {\n')
    words = struct.unpack('<%dI' % (len(packed) // 4), packed)
    for j in range(0, len(words), 12):
        out.write(','.join('0x%xu' % w for w in words[j:j + 12]) + ',\n')
    out.write('};\n')
    out.write('static const AnyModule any_modules[] = {\n')
    for bank, offset, size, i in entries:
        out.write('\t{%s + %d, %d, %d, %d},\n' % (bank, offset, size, starts[i], len(blobs[i])))
    out.write('};\n')
    out.write('enum class AnyExtra { %s };\n' % ', '.join(name for name, _, _ in EXTRA))
    out.write('static const struct { size_t word, size; } any_extra[] = {%s};\n' %
              ', '.join('{%d, %d}' % (starts[i], len(blobs[i])) for i in extra))
print(len(entries), 'replacements,', len(blobs), 'modules,', len(raw), 'bytes packed to', len(packed))
