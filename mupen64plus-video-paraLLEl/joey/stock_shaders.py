# stock_shaders.py: recompiles every SPIR-V binary in parallel-rdp/shaders/slangmosh.hpp (the stock bank: upstream's
# variants plus the NO_STORAGE_8BIT / NO_STORAGE_16BIT fallbacks of cc1ff25 and 2d6568d) from the shader sources, and
# writes the header back with the same code and reflection, only the spirv_bank words and their offsets/lengths new.
# Needed after a change to a shader source that every variant uses (2026-12-08: the colour-combiner chroma key,
# parallel-rdp PR 78); texpack_shaders.py does the same for slangmosh_texpack.hpp.
#
# slangmosh (Granite) is not needed: the NDK's glslc compiles each binary with the defines its resolver conditions in
# the header name (the NO_STORAGE_8BIT = 1 fallbacks also with SMALL_TYPES = 0, as small_types.h requires), and each
# binary is checked with spirv-val (Vulkan 1.1). The reflection bank stays as it is: a change that adds or removes a
# binding needs its records updated too, which this tool refuses to guess.
#
# Usage: python stock_shaders.py [--src DIR] [--header FILE] [--compare] [ndk shader-tools dir]
#   --src     shader sources (default: parallel-rdp/shaders beside the header)
#   --compare compile and report how each binary compares with the header's, write nothing (a check that the tool
#             reproduces what is committed: run it on unchanged sources)
# Joey64 is GPL-3.0-or-later.
import argparse, glob, json, os, re, struct, subprocess, sys, tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SHADERS = os.path.join(HERE, '..', 'parallel-rdp', 'parallel-rdp', 'shaders')

ap = argparse.ArgumentParser()
ap.add_argument('--src', default=SHADERS)
ap.add_argument('--header', default=os.path.join(SHADERS, 'slangmosh.hpp'))
ap.add_argument('--compare', action='store_true')
ap.add_argument('--base', help='the unchanged shader sources: each binary keeps its committed bytes unless the change '
                'alters what it compiles to; its flags are the ones that reproduce the committed binary from --base')
ap.add_argument('tools', nargs='?')
args = ap.parse_args()

def tools_dir():
    if args.tools:
        return args.tools
    sdk = os.environ.get('ANDROID_HOME') or os.path.expanduser('~/AppData/Local/Android/Sdk')
    cands = sorted(glob.glob(os.path.join(sdk, 'ndk', '*', 'shader-tools', '*')))
    if not cands:
        sys.exit('no NDK shader-tools found; pass the directory')
    return cands[-1]

TOOLS = tools_dir()
GLSLC = os.path.join(TOOLS, 'glslc')
SPIRV_VAL = os.path.join(TOOLS, 'spirv-val')

text = open(args.header, newline='').read()
nl = '\r\n' if '\r\n' in text else '\n'
bank_m = re.search(r'(static const uint32_t spirv_bank\[\] =\s*\{)(.*?)(\};)', text, re.S)
bank = [int(x, 16) for x in re.findall(r'0x([0-9a-fA-F]+)', bank_m.group(2))]
code_start = text.index('struct Shaders')
code = text[code_start:]

paths = {}
for s in json.load(open(os.path.join(args.src, 'slangmosh.json')))['shaders']:
    paths[s['name']] = s['path']

# Walk the constructor: a stack of the conditions of the blocks we are in. "if (conds)" opens a block with conds; an
# "else" right after a one-condition block opens one with that condition negated (the headers only use else for
# NO_STORAGE_8BIT == 0).
calls = []  # (match start in code, match end, name, index or None, word offset, byte length, defines)
stack, pending, last_closed = [], None, None
pos = 0
token = re.compile(r'if \(((?:resolver\("\w+", "\w+"\) == \d(?:\s*&&\s*)?)+)\)|\belse\b|\{|\}|'
                   r'this->(\w+)(?:\[(\d+)\])? = device\.request_(?:program|shader)\(spirv_bank \+ (\d+), (\d+)')
body_start = code.index('const Resolver &resolver)')
for m in token.finditer(code, body_start):
    t = m.group(0)
    if t.startswith('if'):
        pending = dict((d, int(v)) for d, v in re.findall(r'resolver\("\w+", "(\w+)"\) == (\d)', m.group(1)))
    elif t == 'else':
        assert last_closed is not None and len(last_closed) == 1, 'else after %r' % last_closed
        (d, v), = last_closed.items()
        pending = {d: 1 - v}
    elif t == '{':
        stack.append(pending or {})
        pending = None
    elif t == '}':
        if not stack:
            break
        last_closed = stack.pop()
    else:
        defines = {}
        for c in stack:
            defines.update(c)
        calls.append((m.start(4), m.end(5), m.group(2), m.group(3), int(m.group(4)), int(m.group(5)), defines))

def stage_args(name):
    path = paths[name]
    ext = os.path.splitext(path)[1]
    return path, {'.comp': 'compute', '.vert': 'vertex', '.frag': 'fragment'}[ext]

tmp = tempfile.mkdtemp()
# Upstream's variants were built unoptimised (-O0), Joey64's fallbacks with -O: with --base each call takes the first
# of these that reproduces its committed binary.
OPTS = ['-O', '-O0', '-Os']

def compile_one(src, path, stage, d, opt, out):
    cmd = [GLSLC, '--target-env=vulkan1.1', opt, '-fshader-stage=' + stage]
    cmd += ['-D%s=%d' % (k, v) for k, v in sorted(d.items())]
    cmd += [os.path.join(src, path), '-o', out]
    subprocess.check_call(cmd)
    subprocess.check_call([SPIRV_VAL, '--target-env', 'vulkan1.1', out])
    data = open(out, 'rb').read()
    assert len(data) % 4 == 0
    return data

# Granite passes a program only the specialization constants its reflection record's spec_constant_mask lists, so a
# constant added to a shader source without its bit in the record is silently left at its default (2026-12-11: the
# N64_DB_STRIP constant 8 in depth_blend, fixed by hand in 5f983847). Each binary's SpecId decorations are checked
# against the record the call unserializes; a missing bit stops the tool. Granite's user constants are 0-7
# (VULKAN_NUM_USER_SPEC_CONSTANTS; set_specialization_constant asserts below 8 in debug builds), so 8 and up warn.
refl_m = re.search(r'static const uint8_t reflection_bank\[\] =\s*\{(.*?)\};', text, re.S)
refl = bytes(int(x, 0) for x in re.findall(r'0x[0-9a-fA-F]+|\d+', refl_m.group(1))) if refl_m else b''
REFL_MASK_OFFSET = 340  # 8-byte 'GRA' magic + 320 bytes of descriptor sets + input, output, push constant size

def spec_ids(data):
    words = struct.unpack('<%dI' % (len(data) // 4), data)
    ids, i = set(), 5
    while i < len(words):
        count, op = words[i] >> 16, words[i] & 0xffff
        if op == 71 and count >= 4 and words[i + 2] == 1:  # OpDecorate <id> SpecId <n>
            ids.add(words[i + 3])
        i += max(count, 1)
    return ids

def check_spec_mask(label, code, call_pos, data):
    m = None
    for m in re.finditer(r'reflection_bank \+ (\d+), (\d+)\)', code[max(0, call_pos - 400):call_pos]):
        pass
    if m is None or not refl:
        sys.exit('%s: no reflection record found before its request; cannot check its spec constants' % label)
    off, size = int(m.group(1)), int(m.group(2))
    mask = struct.unpack_from('<I', refl, off + REFL_MASK_OFFSET)[0]
    ids = spec_ids(data)
    missing = sorted(n for n in ids if not (mask >> n) & 1)
    if missing:
        sys.exit('%s: SPIR-V declares spec constant(s) %s that reflection record %d (mask 0x%x) does not list; Granite '
                 'would drop them. Set those bits in the record.' % (label, missing, off, mask))
    high = sorted(n for n in ids if n >= 8)
    if high:
        print('%s: warning: spec constant(s) %s are past Granite\'s 8 user constants (works in release builds only)'
              % (label, high))

new_bins = []
same = differ = 0
for i, (_, _, name, index, woff, blen, defines) in enumerate(calls):
    d = dict(defines)
    if d.get('NO_STORAGE_8BIT') == 1:
        d.setdefault('SMALL_TYPES', 0)
    path, stage = stage_args(name)
    out = os.path.join(tmp, '%d.spv' % i)
    old = struct.pack('<%dI' % (blen // 4), *bank[woff:woff + blen // 4])
    label = name + ('[%s]' % index if index else '')
    if args.base:
        opt, basebin = None, None
        for o in OPTS:
            b = compile_one(args.base, path, stage, d, o, out)
            if b == old:
                opt, basebin = o, b
                break
        if opt is None:
            opt = '-O'
            basebin = compile_one(args.base, path, stage, d, opt, out)
        data = compile_one(args.src, path, stage, d, opt, out)
        if data == basebin:
            data = old  # the change does not touch this binary: keep the committed bytes
        else:
            print('%-32s %s: changed%s (%d -> %d bytes)' % (label, opt,
                  '' if basebin == old else ', committed binary not reproduced', blen, len(data)))
    else:
        data = compile_one(args.src, path, stage, d, '-O', out)
    if data == old:
        same += 1
    else:
        differ += 1
    if args.compare:
        print('%-32s %-60s %s (%d -> %d bytes)' % (label,
              ' '.join('%s=%d' % kv for kv in sorted(d.items())), 'same' if data == old else 'DIFFERS', blen, len(data)))
    check_spec_mask(label, code, calls[i][0], data)
    new_bins.append(data)
print('%d binaries: %d the same as the header, %d differ' % (len(calls), same, differ))
if args.compare:
    sys.exit(0)

# Lay the binaries out in their old order, then patch every call's offset and length.
order = sorted(range(len(calls)), key=lambda i: calls[i][4])
words, new_off = [], {}
seen = {}
for i in order:
    key = (calls[i][4], calls[i][5])
    if key in seen and new_bins[seen[key]] == new_bins[i]:
        new_off[i] = new_off[seen[key]]  # two calls sharing one binary keep sharing it
        continue
    seen[key] = i
    new_off[i] = len(words)
    words += struct.unpack('<%dI' % (len(new_bins[i]) // 4), new_bins[i])

out_code = []
last = 0
for i, (s, e, *_rest) in enumerate(calls):
    out_code.append(code[last:s])
    out_code.append('%d, %d' % (new_off[i], len(new_bins[i])))
    last = e
out_code.append(code[last:])
bank_lines = [''] + ['\t' + ' '.join('0x%08xu,' % w for w in words[j:j + 8]) for j in range(0, len(words), 8)] + ['']
new_text = (text[:bank_m.start(2)] + nl.join(bank_lines) + text[bank_m.end(2):code_start]) + ''.join(out_code)
open(args.header, 'w', newline='').write(new_text)
print('wrote', args.header, '(%d words, was %d)' % (len(words), len(bank)))
