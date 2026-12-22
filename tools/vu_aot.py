"""Generate private VU0 and VU1 AOT kernels from the local timing study and replay block dumps.

python -I tools/vu_aot.py --study PATH/TO/vu1-aot --output BUILD/ae3_vu1_aot.inc
    [--blocks PATH/TO/*.blocks.txt ...] [--extended] [--vu0-image PATH/TO/4KiB.bin]
Without --blocks only the two boot entries are emitted. Pass the hub and stage dumps
for additional JR destinations. --extended also needs the boot dump, and adds the boot
setup, early dispatcher, main 0x40 entry and the main routines that no dump reached. These additional entries also require
PS2X_VU1_AOT_EXTENDED=1 at runtime. Use PS2X_VU0_AOT=1 for the optional VU0 entries.
--image HASH:PC[,PC...] adds another 16 KiB VU1 program taken from the --blocks dumps, for example
a stage that uploads its own microcode. Its block starts come from the dump records and its JR
routine starts. Its entries are extended entries.
Images and generated code stay outside Git.
"""
import argparse
import collections
import importlib.util
import pathlib
import struct

BOOT = '4ec2b3a8328e5a78'
MAIN = '0e7fc14cda450ac4'
EARLY = 'e5ee3c2b61c0276c'
VU0 = '502e6185a76bdf1f'


def name(p):
    return 'LOI' if p.iBit else vu.lower_name(p.lower)


def routine_starts(image):
    """First nonzero pair after the delay slot of each JR. The main program calls its routines
    through a command list in data memory, so a recording only shows the routines it used."""
    prog = vu.Program(image, [], set())
    starts = set()
    for jump in range(0, len(image) - 16, 8):
        if name(prog.P(jump)) == 'JR':
            pc = jump + 16
            while pc < len(image) and image[pc:pc + 8] == bytes(8):
                pc += 8
            if pc < len(image):
                starts.add(pc)
    return starts


def analyze(image, entries, extra):
    """Enumerate block starts keyed by timing and delay-slot context, including XGKICK waits."""
    prog = vu.Program(image, entries, extra)
    if prog.notes:
        raise ValueError(prog.notes)
    states, work, blocks = {}, [], []

    def intern(pc, sit, pending=None):
        s = prog.canonical(pc, sit)
        key = pc, s.key(), pending
        if key not in states:
            states[key] = len(work)
            work.append((pc, s, pending))
        return states[key]

    starts = {pc: intern(pc, vu.Sit()) for pc in entries}
    for pc, timing, pending in work:
        if len(work) > 4096:
            raise ValueError('state space too large')
        schedule, waits, successors = [], [], {}
        s = timing.copy()
        if name(prog.P(pc)) == 'XGKICK':
            for delay in range(1, s.max_busy() + 1):
                t = s.copy()
                t.advance(delay)
                waits.append(intern(pc, t, pending))
        cycle = 0
        for _ in range(len(image) // 8):
            p = prog.P(pc)
            if schedule and name(p) == 'XGKICK':
                successors[pc] = intern(pc, s, pending)
                break
            stall = vu.pair_stall(s, p)
            s.advance(stall)
            cycle += stall
            schedule.append((cycle, p))
            vu.pair_issue(s, p)
            cycle += 1
            pc = (pc + 8) % len(image)
            if pending:
                kind = pending[0]
                if kind == 'jr':
                    for target in sorted(prog.jr_targets):
                        successors[target] = intern(target, s)
                elif kind in ('b', 'cond'):
                    successors[pending[1]] = intern(pending[1], s)
                    if kind == 'cond':
                        successors[pc] = intern(pc, s)
                elif kind != 'end':
                    raise ValueError(kind)
                break
            pending = vu.transfer_of(p)
        else:
            raise ValueError('unterminated basic block')
        blocks.append((schedule, waits, successors, pending))
    return starts, blocks


def upper(p, write_mac=True):
    """Emit SIMD operands and choose an arithmetic form at generation time."""
    u = p.upper
    op = u & 63
    special = op >= 60
    code = vu.upper_special(u) if special else op
    dest, fs, ft = vu.DEST(u), vu.FS(u), vu.FT(u)
    if vu.upper_name(u) == 'NOP' or not dest and not p.uu.writesClip:
        return None, None
    if special:
        x = f'aotOperand(s.vf[{fs}])'
        if code == 0x1f:
            return 'clip', f'aotClip(s.vf[{fs}], s.vf[{ft}][3])'
        if code == 0x1d:
            return 'vf', f'_mm_andnot_ps(_mm_set1_ps(-0.0f), {x})'
        if 0x10 <= code <= 0x17:
            scale = [1, 16, 4096, 32768][code & 3]
            if code >= 0x14:
                return 'vf', f'aotFtoi({x}, {scale}.0f)'
            expr = f'_mm_cvtepi32_ps(_mm_castps_si128(_mm_loadu_ps(s.vf[{fs}])))'
            return 'vf', expr if scale == 1 else f'_mm_mul_ps({expr}, _mm_set1_ps(1.0f / {scale}))'
    # FMAC folds normalization into its range check. Min/max still need
    # canonical inputs, as do the conversions above.
    minmax = (0x10 <= code <= 0x17) or code in (0x1d, 0x1f, 0x2b, 0x2f)
    load = 'aotOperand' if minmax else '_mm_loadu_ps'
    x, y = f'{load}(s.vf[{fs}])', f'{load}(s.vf[{ft}])'
    if code < 0x1c:
        y = f'aotBroadcast<{code & 3}>({y})'
    elif code < 0x28:
        reg = 'q' if code in (0x1c, 0x20, 0x21, 0x24, 0x25) else 'i'
        scalar = f'vuNormalizeOperand(s.{reg})' if minmax else f's.{reg}'
        y = f'_mm_set1_ps({scalar})'
    if minmax:
        op = 'max' if 0x10 <= code <= 0x13 or code in (0x1d, 0x2b) else 'min'
        return 'vf', f'_mm_{op}_ps({x}, {y})'
    if code == 0x2e:
        if dest != 14:
            raise ValueError('unmodelled outer product mask')
        x = f'_mm_shuffle_ps({x}, {x}, _MM_SHUFFLE(3, 0, 2, 1))'
        y = f'_mm_shuffle_ps({y}, {y}, _MM_SHUFFLE(3, 1, 0, 2))'
        form = 'Mul' if special else 'MSub'
    elif code < 0x10:
        form = ['Add', 'Sub', 'MAdd', 'MSub'][code >> 2]
    elif code <= 0x1e or code == 0x2a:
        form = 'Mul'
    elif code <= 0x2d:
        form = ('M' if code & 1 else '') + ('Sub' if code & 4 else 'Add')
    else:
        raise ValueError(vu.describe(p))
    policy = '' if write_mac else ', false'
    return 'fmac', f'aotFmac<FmacExactForm::{form}, {dest}{policy}>({x}, {y}, s.acc)'


def lower(p, shifted=False, unit0=False):
    """The supported set is closed at generation time. Reject an unexpected opcode."""
    l, op = p.lower, name(p)
    fs, ft, rs, rt = vu.FS(l), vu.FT(l), vu.VIS(l), vu.VIT(l)
    src, arg = f's.vi[{rs}]', f's.vi[{rt}]'
    off, mask = vu.IMM11(l), vu.DEST(l)
    lane = next((c for c in range(4) if mask & (8 >> c)), 3)
    if op in ('NOP', 'WAITQ', 'WAITP'):
        return None, None
    if op == 'LOI':
        return 'code', f's.i = vuNormalizeOperand(std::bit_cast<float>({l:#x}u));'
    if op == 'XTOP':
        return 'vi', 's.top & 1023'
    if op in ('IADDIU', 'ISUBIU', 'IADDI'):
        imm = ((l >> 6 & 31) ^ 16) - 16 if op == 'IADDI' else (l & 2047) | (l >> 10 & 0x7800)
        return 'vi', f'{src} + ({-imm if op=="ISUBIU" else imm})'
    if op in ('IADD', 'ISUB', 'IAND', 'IOR'):
        symbol = dict(IADD='+', ISUB='-', IAND='&', IOR='|')[op]
        return 'vi', f'{src} {symbol} {arg}'
    if op == 'MTIR':
        return 'vi', f'std::bit_cast<int32_t>(s.vf[{fs}][{l >> 21 & 3}])'
    if op == 'MFIR':
        return 'vf', f'_mm_castsi128_ps(_mm_set1_epi32(static_cast<int16_t>({src})))'
    if op == 'ILW':
        return 'vi', f'ilw({src}, {off}, {lane})'
    if op in ('LQ', 'LQI'):
        offset = f'{off} + shift' if shifted else off if op == 'LQ' else 0
        return 'vf', f'_mm_loadu_ps(reinterpret_cast<const float *>(address({src}, {offset})))'
    if op == 'MOVE':
        return 'vf', f'_mm_loadu_ps(s.vf[{fs}])'
    if op == 'MFP':
        return 'vf', '_mm_set1_ps(s.p)'
    if op == 'RNEXT':
        # R changes at issue, in program order. Only the VF result goes through the FMAC pipeline.
        return 'vf', 'nextRandom()'
    if op == 'RINIT':
        return 'code', f's.r = 0x3f800000u | (std::bit_cast<uint32_t>(s.vf[{fs}][{l >> 21 & 3}]) & 0x007fffffu);'
    if op == 'MR32':
        return 'vf', f'_mm_castsi128_ps(_mm_shuffle_epi32(_mm_castps_si128(_mm_loadu_ps(s.vf[{fs}])), _MM_SHUFFLE(0, 3, 2, 1)))'
    if op in ('SQ', 'SQI', 'ISW'):
        value = f'_mm_loadu_ps(s.vf[{fs}])'
        if op == 'ISW':
            value = f'_mm_castsi128_ps(_mm_set1_epi32({arg} & 65535))'
            arg = src
        return 'store', f'aotWrite<{mask}>(reinterpret_cast<float *>(address({arg}, {off if op!="SQI" else 0})), {value});'
    if op == 'FCAND':
        return 'vi', f'(s.clip & {l & 0xffffff:#x}u) != 0u'
    if op == 'FCOR':
        return 'vi', f'(s.clip | {l & 0xffffff:#x}u) == 0xffffffu'
    if op == 'FCGET':
        return 'vi', 's.clip & 4095'
    if op == 'FMAND':
        return 'vi', f's.mac & {src}'
    if op == 'RSQRT' and unit0:
        # Reuse the interpreter's exact Q, signed zero and invalid/divide-by-zero rules.
        return 'div', f'v.execLower({l:#x}u, data, 4096, *v.m_activeGs, v.m_activeMemory, {p.upper:#x}u);'
    if op == 'RSQRT':
        return 'div', f'reciprocalRoot(s.vf[{fs}][{l >> 21 & 3}], s.vf[{ft}][{l >> 23 & 3}]);'
    if op == 'DIV':
        return 'div', f'divide(s.vf[{fs}][{l >> 21 & 3}], s.vf[{ft}][{l >> 23 & 3}]);'
    if op == 'SQRT':
        return 'div', f'squareRoot(s.vf[{ft}][{l >> 23 & 3}]);'
    if op == 'ERLENG':
        return 'div', f'reciprocalLength(s.vf[{fs}]);'
    if op == 'FCSET':
        return 'fcset', f'{l & 0xffffff:#x}u'
    if op == 'XGKICK':
        return 'kick', f'v.startXgkick(static_cast<uint16_t>({src}));'
    if p.lu.pipeline == vu.PIPE_BRANCH:
        reg = lambda r: f'static_cast<int16_t>(v.readBranchVi({r}))'
        if op in ('JR', 'JALR'):
            mask = 0xfff if unit0 else 0x3fff
            return 'branch', f's.branchPending = true; s.branchTarget = (static_cast<uint32_t>({reg(rs)}) * 8u) & {mask:#x}u;'
        target = (p.pc + 8 + off * 8) & 0x3fff
        take = f's.branchPending = true; s.branchTarget = {target:#x};'
        if op in ('B', 'BAL'):
            return 'branch', take
        symbol = dict(IBEQ='==', IBNE='!=', IBLTZ='<', IBGTZ='>', IBLEZ='<=', IBGEZ='>=')[op]
        rhs = '0' if op.endswith('Z') else reg(rt)
        return 'branch', f'if ({reg(rs)} {symbol} {rhs}) {{ {take} }}'
    raise ValueError(vu.describe(p))

def visible_flags(schedule, length):
    """A MAC reader or a handoff must see the last retired FMAC.
    Every earlier FMAC still contributes result and product sticky flags.
    """
    observed = set()
    next_commit = None
    reads = [c for c, p in schedule if name(p) == 'FMAND']
    for c, p in reversed(schedule):
        if upper(p)[0] != 'fmac':
            continue
        ready = c + 4
        if ready > length or next_commit is None or any(ready <= r < next_commit for r in reads):
            observed.add(c)
        if ready <= length:
            next_commit = ready
    return observed


def loop_carries(schedule, length, live, next_write):
    """Carry only unambiguous VF and FMAC writes across a stable back edge.

    At length >= 6, incoming four-cycle writes retire before the earliest
    possible tail issue. Reject lane conflicts and other pending writers so
    the final iteration can enqueue the tail in the original slot order.
    """
    if length < 6 or name(schedule[0][1]) == 'XGKICK':
        return []
    carries = []
    for i, (cycle, p) in enumerate(schedule):
        if p.lu.viWrite and cycle + (p.lu.viLatency or p.lu.latency) > length:
            return []
        delay = cycle + 4 - length
        if delay <= 0:
            continue
        kind = upper(p)[0]
        if kind == 'clip' or name(p) == 'FCSET':
            return []
        if kind == 'fmac':
            carries.append((delay, f'u{i}', 0, 0))
        if p.uu.vfWrite[0] and p.uu.vfWrite[0] == p.lu.vfWrite[0]:
            return []
        result = f'u{i}.value' if kind == 'fmac' else f'u{i}'
        for value, (reg, mask) in ((result, p.uu.vfWrite), (f'l{i}', p.lu.vfWrite)):
            if not reg:
                continue
            # The backwards scan leaves the first issue per lane in next_write.
            # A writer on the retirement cycle itself does not cancel that lane.
            if live[cycle, reg] != mask or any(next_write[reg, bit] < delay for bit in (8, 4, 2, 1) if mask & bit):
                return []
            carries.append((delay, value, reg, mask))
    return carries


def wrap_loop(body_lines, carries, pc, length):
    """Stay in this timing state only while the next full iteration fits.
    On any exit the real pipelines receive the writes with their remaining delays.
    """
    code = []
    for i, (_, _, reg, _) in enumerate(carries):
        kind = '__m128' if reg else 'AotFmac'
        code.append(f'{kind} carry{i}{{}};')
    code.append('for (bool repeat = false; ; repeat = true) {')
    code.extend('    ' + line for line in body_lines)
    code.append(f'    if (singleStep || s.pc != {pc:#x} || v.m_stopRequested || limit - v.m_cycle < {length}) {{')
    for delay, value, reg, mask in carries:
        if reg:
            code.append(f'        pendingVf({reg}, {mask}, {value}, {delay});')
        else:
            code.append(f'        pendingFlags({value}, {delay});')
    code.extend(['        return true;', '    }'])
    for i, (_, value, _, _) in enumerate(carries):
        code.append(f'    carry{i} = {value};')
    code.append('}')
    return code


def body(schedule, pending, shifted=(), prefix=False, unit0=False, self_loop=False):
    """Schedule internal commits. Only the last three issue cycles can outlive this block."""
    length = schedule[-1][0] + 1
    if pending == ('end',):
        # E-bit drains all issued writes. A statically known tail never needs
        # to round-trip through the general scheduler after the delay slot.
        for cycle, pair in schedule[-3:]:
            if pair.uu.vfWrite[0] or pair.lu.vfWrite[0] or upper(pair)[0] in ('fmac', 'clip'):
                length = max(length, cycle + 4)
            if pair.lu.viWrite:
                length = max(length, cycle + (pair.lu.viLatency or pair.lu.latency))
    observed = visible_flags(schedule, length)
    code = []
    add = code.append
    due = collections.defaultdict(list)
    # The reference's latest-write sequence suppresses individual lanes that will be
    # overwritten before they retire (including the two halves of a dependency chain).
    next_write = {}
    live = {}
    for cycle, p in reversed(schedule):
        for reg, mask in (p.uu.vfWrite, p.lu.vfWrite):
            if not reg:
                continue
            surviving = 0
            for bit in (8, 4, 2, 1):
                if mask & bit:
                    if next_write.get((reg, bit), length + 4) >= cycle + 4:
                        surviving |= bit
                    next_write[reg, bit] = cycle
            live[cycle, reg] = surviving
        if p.lu.viWrite:
            reg = p.lu.viWrite.bit_length() - 1
            live[cycle, -reg] = next_write.get(-reg, length + 4) >= cycle + (p.lu.viLatency or p.lu.latency)
            next_write[-reg] = cycle

    carries = loop_carries(schedule, length, live, next_write) if self_loop else []
    # Use the same retirement schedule as any other local write. Register
    # zero is never a VF destination, so it denotes the FMAC flags here.
    for i, (delay, _, reg, mask) in enumerate(carries):
        commit = f'aotWrite<{mask}>(s.vf[{reg}], carry{i})' if reg else f'aotCommitFlags(s, carry{i})'
        due[delay].append(f'if (repeat) {commit};')

    add('const uint64_t base = v.m_cycle;')
    add(f'if (limit - base < {length}) return false;')
    last_tick = 0

    def sync(cycle):
        nonlocal last_tick
        if cycle > last_tick:
            add(f'tick(base + {cycle});')
            last_tick = cycle

    def retire(cycle):
        for c in sorted(k for k in due if k <= cycle):
            # All incoming vector/flag writes have retired before the first local
            # four-cycle commit. Short-latency VI writes cancel stale input first.
            if c >= 4 and last_tick < 3:
                sync(3)
            code.extend(due.pop(c))

    def vf_write(cycle, write, value):
        reg, mask = write
        if not reg:
            return
        if not (0 < reg < 32 and 0 < mask < 16):
            raise ValueError(f'invalid VF write: reg={reg}, mask={mask}')
        if cycle + 4 > length:
            if not carries:
                sync(cycle)
                add(f'pendingVf({reg}, {mask}, {value});')
        else:
            if cycle < 3:
                for c in range(4):
                    if mask & (8 >> c):
                        add(f'v.m_vfLatestWrite[{reg}][{c}] = 0;')
            lanes = live[cycle, reg]
            if lanes:
                due[cycle + 4].append(f'aotWrite<{lanes}>(s.vf[{reg}], {value});')

    for idx, (cycle, p) in enumerate(schedule):
        retire(cycle)
        uk, ue = upper(p, cycle in observed)
        lk, le = lower(p, p.pc in shifted, unit0)
        if unit0 and (lk in ('kick', 'store') or name(p) in ('LQ', 'LQI', 'ILW', 'XTOP')):
            raise ValueError('VU0 kernel only supports register operations')
        last = idx == len(schedule) - 1
        op = name(p)
        if p.suppressed or p.uu.reserved or p.lu.reserved:
            raise ValueError(vu.describe(p))
        if last_tick < 3:
            sync(min(3, cycle))
        if lk in ('div', 'kick') or op == 'MFP' or vu.upper_name(p.upper).endswith('q'):
            sync(cycle)
        if lk == 'kick':
            # The paired upper operation issues on the same cycle. It reads no data memory and
            # the transfer reads no register it writes, so the two halves do not interact.
            if idx:
                raise ValueError('kick must start a block')
            add(f'if (!singleTag(s.vi[{vu.VIS(p.lower)}])) return false;')
        if uk:
            add(f'const auto u{idx} = {ue};')
            if uk == 'clip':
                if cycle + 4 > length:
                    sync(cycle)
                    add(f'v.queueClip(u{idx});')
                else:
                    add(f'const auto clip{idx} = v.m_workingClip = ((v.m_workingClip << 6) | u{idx}) & 0xffffffu;')
                    due[cycle + 4].append(f's.clip = clip{idx};')
            else:
                value = f'u{idx}'
                if uk == 'fmac':
                    if cycle + 4 > length:
                        if not carries:
                            sync(cycle)
                            add(f'pendingFlags(u{idx});')
                    elif cycle not in observed:
                        due[cycle + 4].append(f's.status |= (u{idx}.current | u{idx}.sticky) << 6;')
                    else:
                        due[cycle + 4].append(f'aotCommitFlags(s, u{idx});')
                    value += '.value'
                if p.uu.accWrite:
                    due[cycle + 1].append(f'aotWrite<{p.uu.accWrite}>(s.acc, {value});')
                elif p.uu.vfWrite[0]:
                    vf_write(cycle, p.uu.vfWrite, value)
                elif p.lu.vf_read_lanes(0):
                    raise ValueError('lower reads a temporary vf0')
        # Both halves have read their operands before retiring the upper VF result.
        # The lower half therefore always sees the pre-write shadow.
        if lk == 'vf':
            add(f'const auto l{idx} = {le};')
            vf_write(cycle, p.lu.vfWrite, f'l{idx}')
        elif lk == 'fcset':
            if uk == 'clip':
                raise ValueError('CLIP paired with FCSET')
            if cycle + 4 > length:
                sync(cycle)
                add(f'v.queueFcset({le});')
            else:
                add(f'v.m_workingClip = {le};')
                due[cycle + 4].append(f's.clip = {le};')
        elif lk and lk != 'vi':
            if lk == 'store':
                sync(cycle)
            add(le)
        if p.lu.viWrite:
            reg = p.lu.viWrite.bit_length() - 1
            lat = p.lu.viLatency or p.lu.latency
            if op in ('LQI', 'SQI'):
                le = f's.vi[{reg}] + 1'
            elif op in ('BAL', 'JALR'):
                le = str((p.pc + 16) // 8)
            elif lk != 'vi':
                raise ValueError(vu.describe(p))
            if p.lu.delaysNextBranchRead and (last or schedule[idx+1][1].lu.pipeline == vu.PIPE_BRANCH):
                add(f'v.recordViWriteForBranch({reg}, s.vi[{reg}]);')
            if cycle + lat > length:
                assert lat == 4
                sync(cycle)
                add(f'pendingVi({reg}, {le});')
            else:
                if cycle < 3:
                    add(f'v.m_viLatestWrite[{reg}] = 0; v.m_viReady[{reg}] = 0;')
                if live[cycle, -reg]:
                    add(f'const auto i{idx} = static_cast<int16_t>({le});')
                    due[cycle + lat].append(f's.vi[{reg}] = i{idx};')
        if (last or schedule[idx+1][1].lu.pipeline == vu.PIPE_BRANCH) and not (p.lu.viWrite and p.lu.delaysNextBranchRead):
            add('v.m_viBranchBackupValid = false;')
    retire(length)
    assert not due
    sync(length)
    end = schedule[-1][1]
    nxt = (end.pc + 8) % (4096 if unit0 else 16384)
    if pending and pending[0] != 'end' and vu.transfer_of(end) is None:
        add(f's.pc = s.branchPending ? s.branchTarget : {nxt:#x};')
        add('s.branchPending = false;')
    else:
        adjust = ' + (shift ? 0x800 : 0)' if shifted else ''
        add(f's.pc = {nxt:#x}{adjust};')
    if not prefix:
        add('++vu1AotStats.blocks;')
    add(f'vu1AotStats.pairs += {len(schedule)};')
    if carries:
        code = wrap_loop(code, carries, schedule[0][1].pc, length)
    else:
        add('return true;')
    return '\n        '.join(code)


def boot_loop(blocks):
    """Share the first and subsequent iterations of both buffers only after checking
    the issue schedules and every opcode. The differing LQ offsets select a buffer."""
    schedules = {s[0][1].pc: s for s, *_ in blocks}
    loop = schedules[0x78]
    shifted = set()
    for (a, p), (b, q) in zip(loop, schedules[0x878], strict=True):
        if a != b or p.pc + 0x800 != q.pc or p.upper != q.upper:
            raise ValueError('incompatible boot loop timing or upper')
        if p.lower != q.lower:
            if (name(p) != 'LQ' or (p.lower >> 11) != (q.lower >> 11) or
                    vu.IMM11(q.lower) != vu.IMM11(p.lower) + 8):
                raise ValueError('incompatible boot load')
            shifted.add(p.pc)
    for start in (0x48, 0x848):
        tail = [(c-6, p.pc) for c, p in schedules[start][6:]]
        if tail != [(c, p.pc) for c, p in schedules[start+0x30]]:
            raise ValueError('different first iteration')
    return body(loop, None, shifted)


def identify(programs, size, method):
    """Separate comparators so a VU0 lookup can only read 4 KiB."""
    yield f'    static unsigned {method}(const uint8_t *code) {{'
    for n, (image, _, _) in enumerate(programs, 1):
        if len(image) != size:
            continue
        words = struct.unpack(f'<{size // 8}Q', image)
        yield f'        static constexpr uint64_t image{n}[] = {{'
        for k in range(0, len(words), 6):
            yield '            ' + ''.join(f'0x{w:016x}ull,' for w in words[k:k+6])
        yield f'        }};\n        if (std::memcmp(code, image{n}, sizeof(image{n})) == 0) return {n};'
    yield '        return 0;\n    }'


def generate(programs):
    entries, extra_entries, steps, bodies, jumps = [], [], [], {}, {}
    for n, (image, starts, blocks) in enumerate(programs, 1):
        base = len(steps)
        unit0 = len(image) == 4096
        for pc, index in starts.items():
            normal = unit0 or (n == 1 and pc in (0x48, 0x848)) or (n == 2 and pc == 8)
            target = entries if normal else extra_entries
            target.append(f'        if (image == {n} && pc == {pc:#x}) return {base + index};')
        for index, (schedule, waits, targets, pending) in enumerate(blocks):
            first = schedule[0][1]
            loop = n == 1 and first.pc in (0x48, 0x848, 0x78, 0x878)
            if loop and first.pc in starts:
                text = body(schedule[:6], None, prefix=True)
            elif not loop:
                self_loop = pending == ('cond', first.pc) and targets.get(first.pc) == index
                text = body(schedule, pending, unit0=unit0, self_loop=self_loop)
            case = [f'        case {len(steps)}: // pc {first.pc:#x}']
            if name(first) == 'XGKICK':
                case.append('            if (v.m_xgkick.active) {')
                case.append('                const auto begin = v.m_cycle;')
                case.append('                advanceKick(limit);')
                case.append('                if (v.m_cycle == limit || v.m_stopRequested) return -1;')
                if waits:
                    ids = ', '.join(str(base + w) for w in waits)
                    case.append(f'                static constexpr int waited[] = {{ {ids} }};')
                    case.append(f'                return waited[std::min<uint64_t>(v.m_cycle - begin, {len(waits)}) - 1];')
                case.append('            }')
            if not loop or first.pc in starts:
                b = bodies.setdefault(text, len(bodies))
                case.append(f'            if (!body{b}()) return -1;')
            if loop:
                case.append(f'            if (!bootLoop({8 if first.pc >= 0x800 else 0})) return -1;')
            if not targets:
                assert pending == ('end',)
                case.append('            return -2;')
            elif len(targets) == 1 and pending != ('jr',):
                case.append(f'            return {base + next(iter(targets.values()))};')
            else:
                edges = tuple((pc, base + index) for pc, index in sorted(targets.items()))
                j = jumps.setdefault(edges, len(jumps))
                case.append(f'            return jump{j}();')
            steps.append('\n'.join(case))
        print(f'{len(starts)} entries, {len(blocks)} timing states, {sum(len(s) for s, *_ in blocks)} scheduled pairs')
    yield '// Local, generated from game microcode. Do not redistribute.'
    yield from identify(programs, 16384, 'identify')
    if any(len(image) == 4096 for image, _, _ in programs):
        yield '#define PS2X_HAS_VU0_AOT 1'
        yield from identify(programs, 4096, 'identifyVu0')
    yield '    static int entry(unsigned image, uint32_t pc) {'
    yield from entries
    if extra_entries:
        yield '        static const bool extended = [] {'
        yield '            const char *flag = std::getenv("PS2X_VU1_AOT_EXTENDED");'
        yield '            return flag && std::strcmp(flag, "1") == 0;'
        yield '        }();'
        yield '        if (!extended) return -1;'
        yield from extra_entries
    yield '        return -1;\n    }'
    for edges, j in jumps.items():
        yield f'    int jump{j}() const {{\n        switch (s.pc) {{'
        for pc, target in edges:
            yield f'        case {pc:#x}: return {target};'
        yield '        default: return -1;\n        }\n    }'
    yield '    PS2X_VU_NOINLINE bool bootLoop(int shift) {\n        ' + boot_loop(programs[0][2]) + '\n    }'
    for text, b in bodies.items():
        yield f'    PS2X_VU_NOINLINE bool body{b}() {{\n        {text}\n    }}'
    yield '    int step(int block) {\n        switch (block) {'
    yield from steps
    yield '        default: return -1;\n        }\n    }'
    print(f'{len(bodies)} distinct scheduled bodies, {len(jumps)} transition tables')


def main():
    global vu
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--study', type=pathlib.Path, required=True)
    parser.add_argument('--blocks', type=pathlib.Path, nargs='+')
    parser.add_argument('--extended', action='store_true')
    parser.add_argument('--vu0-image', type=pathlib.Path)
    parser.add_argument('--image', action='append', default=[], metavar='HASH:PC[,PC...]',
                        help='additional VU1 program image found in the --blocks dumps (needs --extended)')
    parser.add_argument('--output', type=pathlib.Path, required=True)
    args = parser.parse_args()
    if args.extended and not args.blocks:
        parser.error('--extended requires the boot and main --blocks dumps')
    if args.image and not args.extended:
        parser.error('--image requires --extended')
    spec = importlib.util.spec_from_file_location('vu1_static', args.study / 'vu1_static.py')
    vu = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(vu)

    def fnv(image):
        h = 0xcbf29ce484222325
        for byte in image:
            h = ((h ^ byte) * 0x100000001b3) & 0xffffffffffffffff
        return h

    def load(key, path=None):
        image = (path or args.study / 'images' / (key + '.bin')).read_bytes()
        if fnv(image) != int(key, 16) or len(image) != (4096 if key == VU0 else 16384):
            raise ValueError(f'wrong image for {key}')
        return image

    image = load(BOOT)
    boot_entries = [0x48, 0x848] + ([0] if args.extended else [])
    programs = [(image, *analyze(image, boot_entries, set()))]
    if args.blocks:
        dumps = [pr for path in args.blocks for pr in vu.load_dump(path).values()]
        for key in ([MAIN, EARLY] if args.extended else [MAIN]):
            image = load(key)
            records = [r['steps'] for pr in dumps if bytes(pr['image']) == image
                       for r in pr['records'] if r['steps']]
            if not records:
                raise ValueError(f'no matching block records for image {key}')
            starts = {r[0][0] for r in records}
            splits = {(r[-1][0] + 8) % len(image) for r in records if len(r) == 64}
            entries = [8, 0x40] if args.extended and key == MAIN else [8]
            targets = starts - splits
            if args.extended and key == MAIN:
                targets |= routine_starts(image)
            programs.append((image, *analyze(image, entries, targets - {8})))
    if args.vu0_image:
        image = load(VU0, args.vu0_image)
        # JALR target observed in the VU0 trace. All other indirect targets
        # must be known links or return to the interpreter.
        programs.append((image, *analyze(image, [0, 0x88, 0xf0, 0x348, 0x4b0, 0xcd0], {0x640})))
    # Appended after the fixed programs so their generated code and block numbers stay the same.
    for spec in args.image:
        key, _, pcs = spec.partition(':')
        entries = [int(pc, 16) for pc in pcs.split(',') if pc]
        found = {bytes(pr['image']) for pr in dumps if len(pr['image']) == 16384 and fnv(pr['image']) == int(key, 16)}
        if len(found) != 1 or not entries:
            raise ValueError(f'expected one 16 KiB image and at least one entry for {spec}')
        image, = found
        if any(image == p[0] for p in programs):
            raise ValueError(f'image {key} is already generated')
        records = [r['steps'] for pr in dumps if bytes(pr['image']) == image for r in pr['records'] if r['steps']]
        starts = {r[0][0] for r in records}
        splits = {(r[-1][0] + 8) % len(image) for r in records if len(r) == 64}
        targets = (starts - splits) | routine_starts(image)
        programs.append((image, *analyze(image, entries, targets - set(entries))))
    result = '\n'.join(generate(programs)) + '\n'
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(result, encoding='ascii')


if __name__ == '__main__':
    main()
