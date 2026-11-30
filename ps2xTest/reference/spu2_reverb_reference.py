"""Reference model for the SPU2 reverb test: documented formulas only (psx-spx), written separately from the C++."""
import re
import sys

gauss = [int(x) for x in re.findall(r'-?\d+', open(sys.argv[1]).read().split('{', 1)[1])]
assert len(gauss) == 512
FIR = [-0x0001, 0, 0x0002, 0, -0x000A, 0, 0x0023, 0, -0x0067, 0, 0x010A, 0, -0x0268, 0, 0x0534, 0,
       -0x0B90, 0, 0x2806, 0x4000, 0x2806, 0, -0x0B90, 0, 0x0534, 0, -0x0268, 0, 0x010A, 0, -0x0067, 0,
       0x0023, 0, -0x000A, 0, 0x0002, 0, -0x0001]


def s16(x):
    return (x + 0x8000) % 0x10000 - 0x8000


def cl(x):
    return max(-0x8000, min(0x7FFF, x))


def mul(a, b):
    return (a * b) >> 15


FRAMES = 400
# voice: constant 0x7000 samples, pitch 0x1000, envelope 0, 14336, 28672, 32767, 32767...
samples = [0, 0, 0] + [0x7000] * (FRAMES + 8)
env = [0, 14336, 28672, 32767]
voice = []
for t in range(FRAMES):
    smp = ((gauss[255] * samples[t]) >> 15) + ((gauss[511] * samples[t + 1]) >> 15) + \
          ((gauss[256] * samples[t + 2]) >> 15) + ((gauss[0] * samples[t + 3]) >> 15)
    voice.append((smp * env[min(t, 3)]) >> 15)

VOLL, VOLR = 0x7FFE, 0x4000
vol = dict(vIIR=s16(0x6F60), vCOMB1=s16(0x4FA8), vCOMB2=s16(0xBCE0), vCOMB3=s16(0x4510), vCOMB4=s16(0xBEF0),
           vWALL=s16(0xA680), vAPF1=s16(0x5680), vAPF2=s16(0x52C0), vLIN=s16(0x8000), vRIN=s16(0x8000))
adr = dict(dAPF1=3, dAPF2=2, mLSAME=20, mRSAME=24, mLCOMB1=18, mRCOMB1=22, mLCOMB2=15, mRCOMB2=19, dLSAME=17, dRSAME=21,
           mLDIFF=40, mRDIFF=44, mLCOMB3=37, mRCOMB3=41, mLCOMB4=35, mRCOMB4=39, dLDIFF=38, dRDIFF=42,
           mLAPF1=60, mRAPF1=64, mLAPF2=70, mRAPF2=74)
SIZE = 0x10000
mem = [0] * SIZE
pos = 0
inp = [[0] * 64, [0] * 64]
outb = [[0] * 64, [0] * 64]
frames = []
for t in range(FRAMES):
    left = mul(voice[t], VOLL)
    right = mul(voice[t], VOLR)
    h = t & 63
    inp[0][h] = cl(left)
    inp[1][h] = cl(right)
    side = t & 1
    S = 'R' if side else 'L'
    O = 'L' if side else 'R'

    def a(name, adjust=0):
        return (pos + adr[name] + SIZE + adjust) % SIZE

    filtered = sum(FIR[i] * inp[side][(h + 64 - 38 + i) & 63] for i in range(39))
    x = mul(cl(filtered >> 15), vol['v' + S + 'IN'])
    same_prev = mem[a('m' + S + 'SAME', -1)]
    diff_prev = mem[a('m' + S + 'DIFF', -1)]
    same = mul(x + mul(mem[a('d' + S + 'SAME')], vol['vWALL']) - same_prev, vol['vIIR']) + same_prev
    diff = mul(x + mul(mem[a('d' + O + 'DIFF')], vol['vWALL']) - diff_prev, vol['vIIR']) + diff_prev
    out = sum(mul(mem[a('m' + S + 'COMB%d' % k)], vol['vCOMB%d' % k]) for k in (1, 2, 3, 4))
    src1 = mem[a('m' + S + 'APF1', -adr['dAPF1'])]
    apf1 = out - mul(src1, vol['vAPF1'])
    out = src1 + mul(apf1, vol['vAPF1'])
    src2 = mem[a('m' + S + 'APF2', -adr['dAPF2'])]
    apf2 = out - mul(src2, vol['vAPF2'])
    out = src2 + mul(apf2, vol['vAPF2'])
    mem[a('m' + S + 'SAME')] = cl(same)
    mem[a('m' + S + 'DIFF')] = cl(diff)
    mem[a('m' + S + 'APF1')] = cl(apf1)
    mem[a('m' + S + 'APF2')] = cl(apf2)
    outb[side][h] = cl(out)
    outb[side ^ 1][h] = 0
    rev = [cl(sum(FIR[i] * outb[c][(h + 64 - 38 + i) & 63] for i in range(39)) >> 14) for c in (0, 1)]
    if side:
        pos = (pos + 1) % SIZE
    frame = []
    for c in (0, 1):
        mix = mul(rev[c], 0x7FFF)              # EVOL
        core0 = cl(mul(cl(mix), 0x7FFE))       # core 0 master
        ext = mul(core0, 0x7FFE)               # core 1 AVOL
        frame.append(cl(mul(cl(ext), 0x7FFE)))  # core 1 master
    frames.append(tuple(frame))

checksum = 0
for i, (l, r) in enumerate(frames):
    checksum = (checksum * 31 + (l & 0xFFFF) * 65536 + (r & 0xFFFF)) & 0xFFFFFFFF
print('checksum 0x%08x' % checksum)
print('peak', max(max(abs(l), abs(r)) for l, r in frames))
for i in (40, 41, 100, 101, 250, 399):
    print(i, frames[i])
