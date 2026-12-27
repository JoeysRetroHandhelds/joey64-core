# fine_dither.py: builds joey/fine_dither.inc, the depth blend drawn with in upscaled passes at 2x, 4x and 8x
# (FINE_DITHER=1, shaders/memory_interfacing.h): the bank's depth blend with the dither of native-resolution primitives
# read by sample. The bank keeps its own for passes at 1x, so the shaders a 1x session prepares don't change. The steps
# without a power of two get the same code from any_scale.py.
#
# Three kinds of each of the bank's eight: as the bank has it, with sample_major.inc's memory layout (sm8250.hpp's GPUs),
# and for passes shaded by snap.inc's grouped rasterizer (SNAP=1). The bindings are the bank's; SNAP also reads the
# triangle setup.
#
# --check also compiles them without FINE_DITHER and compares: the first kind with slangmosh.hpp, the second with
# sample_major.inc, the last with the modules snap.inc had (git show 7ce0589c), to the byte.
#
# --simple builds joey/simple_blend.inc instead: the same modules with the simple blends' own path (SIMPLE_BLEND=1,
# shaders/simple_blend.h).
#
# --depth-skip builds joey/depth_skip.inc: those with SIMPLE_BLEND=1 and the 1x programs, each leaving out the read of the old
# depth when constant 7's bit 25 is set (DEPTH_SKIP=1, shaders/memory_interfacing.h).
#
# Usage: python fine_dither.py [--check] [--simple] [--depth-skip] [ndk shader-tools dir]
# Joey64 is GPL-3.0-or-later.
import glob, os, re, struct, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
SHADERS = os.path.join(HERE, '..', 'parallel-rdp', 'parallel-rdp', 'shaders')
sdk = os.environ.get('ANDROID_HOME') or os.path.expanduser('~/AppData/Local/Android/Sdk')
SIMPLE = '--simple' in sys.argv
SKIP = '--depth-skip' in sys.argv
NAME = 'depth_skip' if SKIP else 'simple' if SIMPLE else 'fine'
args = [a for a in sys.argv[1:] if a not in ('--check', '--simple', '--depth-skip')]
TOOLS = args[0] if args else sorted(glob.glob(os.path.join(sdk, 'ndk', '*', 'shader-tools', '*')))[-1]

STORAGE = [dict(SMALL_TYPES=1, NO_STORAGE_8BIT=0), dict(SMALL_TYPES=0, NO_STORAGE_8BIT=0),
           dict(SMALL_TYPES=0, NO_STORAGE_8BIT=1), dict(SMALL_TYPES=0, NO_STORAGE_8BIT=1, NO_STORAGE_16BIT=1)]
KINDS = [{}, dict(SAMPLE_MAJOR=1), dict(SNAP=1)]

def build(job):
    defines, out = job
    subprocess.check_call([os.path.join(TOOLS, 'glslc'), '--target-env=vulkan1.1', '-O', '-fshader-stage=compute'] +
                          ['-D%s=%d' % kv for kv in sorted(defines.items())] +
                          [os.path.join(SHADERS, 'depth_blend.comp'), '-o', out])
    subprocess.check_call([os.path.join(TOOLS, 'spirv-val'), '--target-env', 'vulkan1.1', out])
    return open(out, 'rb').read()

def build_all(extra):
    with tempfile.TemporaryDirectory() as tmp, ThreadPoolExecutor(os.cpu_count()) as pool:
        return list(pool.map(build, [(dict(s, SUBGROUP=sg, DEBUG_ENABLE=0, **k, **extra), os.path.join(tmp, '%d_%d_%d.spv' % (a, b, sg)))
                                     for a, k in enumerate(KINDS) for b, s in enumerate(STORAGE) for sg in (0, 1)]))

def words(text):
    w = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]+)', text)]
    return struct.pack('<%dI' % len(w), *w)

if '--check' in sys.argv:
    plain = build_all({})
    bank = words(re.search(r'spirv_bank\[\] =\s*\{(.*?)\};', open(os.path.join(SHADERS, 'slangmosh.hpp')).read(), re.S).group(1))
    snap = subprocess.check_output(['git', '-C', HERE, 'show', '7ce0589c:./../parallel-rdp/parallel-rdp/snap.inc']).decode()
    planes = [words(m) for m in re.findall(r'planes_\d+\[\] = \{(.*?)\};', open(os.path.join(SHADERS, 'sample_major.inc')).read(), re.S)]
    for i in range(8):
        a = plain[i] in bank
        b = plain[16 + i] == words(re.search(r'uint32_t blend%d\[\] = \{(.*?)\};' % i, snap, re.S).group(1))
        c = plain[8 + i] in planes
        print(i, "the bank's:", a, " sample_major.inc's:", c, " snap.inc's:", b)
        if not (a and b and c):
            sys.exit('not the same')

if SKIP:
    KINDS = [dict(k, FINE_DITHER=1, SIMPLE_BLEND=1) for k in KINDS] + [{}, dict(SAMPLE_MAJOR=1)]
    blobs = build_all(dict(DEPTH_SKIP=1))
    # No 8/16-bit storage: small arithmetic over wide storage, and the native blend shortcut.
    KINDS.append({})
    with tempfile.TemporaryDirectory() as tmp:
        for extra in [dict(SMALL_TYPES=1), dict(NATIVE_BLEND=1)]:
            for sg in (0, 1):
                blobs.append(build((dict({**STORAGE[3], **extra}, DEPTH_SKIP=1, DEBUG_ENABLE=0, SUBGROUP=sg),
                                    os.path.join(tmp, 'wide.spv'))))
else:
    blobs = build_all(dict(FINE_DITHER=1, **(dict(SIMPLE_BLEND=1) if SIMPLE else {})))
PACK = ("const z=require('zlib'),c=z.constants;process.stdout.write(z.zstdCompressSync(require('fs').readFileSync(0),"
        "{params:{[c.ZSTD_c_compressionLevel]:19,[c.ZSTD_c_windowLog]:24}}))")
raw = b''.join(blobs)
packed = subprocess.run(['node', '-e', PACK], input=raw, stdout=subprocess.PIPE, check=True).stdout
size = len(packed)
packed += bytes(-size % 4)
with open(os.path.join(HERE, 'depth_skip.inc' if SKIP else 'simple_blend.inc' if SIMPLE else 'fine_dither.inc'), 'w', newline='\n') as out:
    out.write('// Generated by joey/fine_dither.py%s. Rebuild when shaders/depth_blend.comp or what it includes changes.\n' % (' --depth-skip' if SKIP else ' --simple' if SIMPLE else ''))
    out.write('static const size_t %s_packed_size = %d, %s_size = %d;\n' % (NAME, size, NAME, len(raw)))
    out.write('static const uint32_t %s_packed[] = {\n' % NAME)
    w = struct.unpack('<%dI' % (len(packed) // 4), packed)
    for j in range(0, len(w), 12):
        out.write(','.join('0x%xu' % x for x in w[j:j + 12]) + ',\n')
    out.write('};\n')
    if SKIP:
        out.write('// --depth-skip adds kinds 3 and 4 for native/plain and native/sample-major, 5 for wide small/native blend.\n')
    out.write('// [as the bank, sample-major, for the grouped rasterizer][small types, 32-bit, no 8-bit storage, no 16-bit storage][subgroups]\n')
    out.write('static const struct { size_t word, size; } %s_modules[%d][4][2] = {\n' % (NAME, len(KINDS)))
    at = 0
    for k in range(len(KINDS)):
        rows = []
        for b in range(2 if k == 5 else 4):
            pair = []
            for sg in range(2):
                n = len(blobs[k * 8 + b * 2 + sg])
                pair.append('{%d, %d}' % (at // 4, n))
                at += n
            rows.append('{%s}' % ', '.join(pair))
        out.write('\t{%s},\n' % ', '.join(rows))
    out.write('};\n')
print(len(blobs), 'modules,', len(raw), 'bytes packed to', size)
