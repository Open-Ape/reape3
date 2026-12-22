"""Authored IRX. Only guest instructions call kernel imports or write observations."""
from collections import defaultdict
import struct
from boot import i, r, constant, irx


class Client:
    def __init__(self):
        self.text = []
        self.calls = defaultdict(dict)
        self.labels = {}
        self.references = []

    def label(self, name):
        self.labels[name] = 4*len(self.text)

    def address(self, reg, name):
        self.references.append((len(self.text), reg, name))
        self.text.append(0)

    def arg(self, reg, value):
        self.text.append(i(9, 0, reg, value))

    def ptr(self, reg, offset):
        self.text.append(i(9, 28, reg, 0x1000+offset))

    def save(self, reg, offset):
        self.text.append(i(43, 28, reg, 0x1000+offset))

    def load(self, reg, offset):
        self.text.extend([i(35, 28, reg, 0x1000+offset), 0])

    def put(self, offset, value):
        self.text.extend(constant(8, value))
        self.save(8, offset)

    def call(self, lib, slot):
        self.calls[lib].setdefault(slot, []).append(len(self.text))
        self.text.extend([0, 0])

    def finish(self):
        rel = []
        for at, reg, name in self.references:
            self.text[at] = i(9, 28, reg, self.labels[name])
        for lib, slots in self.calls.items():
            version = {"ioman": 0x102, "stdio": 0x102}.get(lib, 0x101)
            self.text.extend([0x41e00000, 0, version, *struct.unpack("<II", lib.encode().ljust(8,b"\0"))])
            for slot, refs in slots.items():
                for at in refs:
                    self.text[at] = 0x0c000000 | len(self.text)
                    rel.append((at*4, 4))
                self.text.extend([r(8,0,31), i(9,0,0,slot)])
            self.text.extend([0,0])
        assert len(self.text)<=1024
        return irx(self.text, sorted(rel), bss=0x2000)


def objects(a):
    # The BSS starts zeroed. Semaphore max=1, empty event and FIFO mailbox.
    a.put(172,1)
    for lib,pos in (("thsemap",176), ("thevent",180), ("thmsgbx",184)):
        a.ptr(4,160)
        a.call(lib,4)
        a.save(2,pos)


def consumer(a):
    a.put(192,20000)
    a.ptr(4,192)
    a.address(5,"alarm")
    a.ptr(6,0)
    a.call("thbase",35)
    a.save(2,200)
    a.load(4,176)
    a.call("thsemap",8)
    a.save(2,204)
    a.load(4,176)
    a.call("thsemap",9)
    a.save(2,208)
    a.put(264,1)
    for slot,offset in [(10,212),(11,216)]:
        a.load(4,180)
        a.arg(5,3)
        a.arg(6,0x11)  # OR and clear
        a.ptr(7,220)
        a.call("thevent",slot)
        a.save(2,offset)
    a.ptr(4,224)
    a.load(5,184)
    a.call("thmsgbx",8)
    a.save(2,228)
    a.call("thbase",24)
    a.save(2,232)
    a.arg(4,0)
    a.call("thbase",27)
    a.save(2,236)
    a.load(4,176)
    a.call("thsemap",8)
    a.save(2,268)


def producer(a):
    a.load(8,144)
    a.text.extend([i(4,8,0,-3),0])
    for off in [240,244]:
        a.load(4,8)
        a.call("thbase",25)
        a.save(2,off)
    a.load(8,264)
    a.text.extend([i(4,8,0,-3),0])
    a.load(4,180)
    a.arg(5,2)
    a.call("thevent",6)
    a.save(2,248)
    a.load(4,184)
    a.ptr(5,272)
    a.call("thmsgbx",6)
    a.save(2,252)
    a.load(4,176)
    a.call("thsemap",5)
    a.save(2,288)


def alarm(a):
    a.label("alarm")
    a.text.extend([i(9,29,29,-32), i(43,29,31,28), i(43,29,4,24),
                   i(35,4,4,176),0])
    a.call("thsemap",7)
    a.text.extend([i(35,29,4,24),i(35,29,31,28),i(43,4,2,256),
                   i(35,4,8,260),0,i(9,8,8,1),i(43,4,8,260),
                   i(9,0,2,0),r(8,0,31),i(9,29,29,32)])


def devices(a):
    a.arg(4,1024)
    a.arg(5,0)
    a.call("heaplib",4)
    a.save(2,300)
    for off,slot,size in ((304,8,0),(308,6,64),(312,8,0),(316,6,4096),
                          (320,7,None),(324,8,0),(328,5,0)):
        a.load(4,300)
        if size is None:
            a.load(5,308)
        else:
            a.arg(5,size)
        a.call("heaplib",slot)
        if slot != 5:
            a.save(2,off)
    for pos,name in [(400,b"rom0:SYSMEM"),(416,b"rom0:NOFILE"),(432,b"rom0:ADDDRV")]:
        for j,word in enumerate(struct.unpack("<4I",name.ljust(16,b"\0"))):
            a.put(pos+j*4,word)
    a.ptr(4,400)
    a.arg(5,1)
    a.arg(6,0)
    a.call("ioman",4)
    a.save(2,332)
    a.put(460,0x513a)
    a.put(496,0xfa27)
    a.load(4,332)
    a.ptr(5,464)
    a.arg(6,32)
    a.call("ioman",6)
    a.save(2,336)
    a.load(4,332)
    a.call("ioman",5)
    a.save(2,340)
    for off,path in [(344,416),(348,432)]:
        a.ptr(4,path)
        a.call("modload",6)
        a.save(2,off)


def copy_probe():
    # Exercise the pinned ROM word-copy routine once in place, then in low RAM.
    code = constant(4,0xbfc4ac58) + [i(9,0,5,0xc0), i(9,0,6,56), r(9,31,4), 0]
    code += [i(9,0,4,0x300), i(9,0,5,0x320), i(9,0,6,4)]
    code += constant(25,0x800000c0) + [r(9,31,25), 0, 13]
    return irx(code)


def disc_client():
    # One logical sector from the beginning of IOPRP300 on the pinned ISO.
    a = Client()
    a.text += [i(9,29,29,-32), i(43,29,31,28)]
    a.arg(4,0)
    a.call("cdvdman",4)
    a.save(2,0)
    a.put(252,0x1122)
    a.put(2304,0x3344)
    a.put(32,1)  # One attempt, default spindle, 2048 data bytes.
    a.arg(4,3440)
    a.arg(5,1)
    a.ptr(6,256)
    a.ptr(7,32)
    a.call("cdvdman",6)
    a.save(2,4)
    a.arg(4,0)
    a.call("cdvdman",11)
    a.save(2,8)
    a.call("cdvdman",8)
    a.save(2,12)
    a.put(16,1)
    a.text += [i(4,0,0,-1),0]
    return a.finish()


def dma_client():
    # Register the SIO2-out virtual interrupt with retail INTRMAN. Keep
    # the callback independent of the interrupted register set and GP.
    a = Client()
    a.text += [i(9,29,29,-32), i(43,29,31,28)]
    a.arg(4,0x2d)  # 0x27 is the bus error, bank two starts at 0x28
    a.arg(5,1)
    a.address(6,"handler")
    a.ptr(7,0)
    a.call("intrman",4)
    a.save(2,4)
    a.arg(4,0x2d)
    a.call("intrman",6)
    a.save(2,8)
    a.put(256,0x1181)
    a.text += constant(9,0xbf801500)
    a.text += [i(35,9,8,0x70),0] + constant(10,0x880000)
    a.text += [r(37,8,8,10), i(43,9,8,0x70)]
    for channel, buffer, control in [(0x40,256,0x01000201), (0x50,512,0x41000200)]:
        a.ptr(8,buffer)
        a.text += [i(43,9,8,channel)]
        a.text += constant(8,0x10024) + [i(43,9,8,channel+4)]
        a.text += constant(8,control) + [i(43,9,8,channel+8)]
    a.text += constant(9,0xbf808200)
    a.text += constant(8,0x100402) + [i(43,9,8,0)]
    a.arg(8,1)
    a.text += [i(43,9,8,0x68)]
    a.load(8,0)
    a.text += [i(4,8,0,-3),0]
    a.put(12,1)
    a.text += [i(4,0,0,-1),0]  # observe a stable state after guest return
    a.label("handler")
    a.text += [i(35,4,8,0), i(35,4,9,512), i(9,8,8,1), i(43,4,9,16),
               i(43,4,8,0), r(8,0,31), i(9,0,2,1)]
    return a.finish()


def exercise():
    a = Client()
    a.text += [i(9,29,29,-32),i(43,29,31,28)]
    a.save(28,0)
    a.save(29,4)
    objects(a)
    a.put(32,0x02000000)  # TH_C
    a.put(44,0x1000)
    a.put(48,32)
    for j in range(2):
        a.address(8,j)
        a.save(8,40)
        a.ptr(4,32)
        a.call("thbase",4)
        a.save(2,8+4*j)
    for j in range(2):
        a.load(4,8+4*j)
        a.ptr(5,64+32*j)
        a.call("thbase",6)
        a.save(2,16+4*j)
    a.text += [i(35,29,31,28),i(9,0,2,0),r(8,0,31),i(9,29,29,32)]
    for j in range(2):
        a.label(j)
        pos = 64+32*j
        a.save(4,pos)
        a.save(28,pos+4)
        a.save(29,pos+8)
        a.put(128,j+1)
        a.arg(4,32)
        a.call("thbase",16)
        a.load(8,128)
        a.save(8,pos+12)
        if j == 0:
            a.arg(4,0)
            a.arg(5,16)
            a.call("thbase",14)
            a.save(2,136)
            a.arg(4,1000)
            a.call("thbase",33)
            a.save(2,140)
            a.load(8,132)
            a.save(8,144)
            consumer(a)
        else:
            a.put(132,3)
            producer(a)
            a.load(8,84)
            a.text.extend([i(4,8,0,-3),0])
            devices(a)
        a.save(29,pos+16)
        a.put(pos+20,1)
        if j == 1:
            a.ptr(4,512)  # empty reboot command
            a.arg(5,0)
            a.call("modload",4)
        a.call("thbase",8)
        a.text.append(13)  # returning from ExitThread is a failure
    alarm(a)
    return a.finish()
