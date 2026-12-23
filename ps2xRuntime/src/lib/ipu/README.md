# IPU: the console's picture chip

The console decodes MPEG video with two partners: a library in the game reads the headers, the motion vectors and the
reference pictures, and a chip decodes the codes, the coefficients and the colours. This is the chip. The library stays
the game's own code and talks to it through the same registers as on the console. Only the standard library is used.

| File | Task |
| --- | --- |
| `ipu.h` | `Chip`: registers, the ten commands, both FIFOs, DMA channels 3 and 4 |
| `input.h` | the bits that were fetched but not used yet |
| `codes.h` | the variable-length codes of MPEG-1 and MPEG-2, and the two scans |
| `picture.h` | inverse cosine transform, colours, dither, palette |

```cpp
ipu::Chip chip({main_memory, scratchpad});
if (ipu::Chip::has(address)) chip.write(address, value); // 0x100020xx, 0x1000B0xx, 0x1000B4xx
...
const auto raised = chip.take_interrupts();              // INTC 8, DMAC 3 and 4: raising them is the caller's task
```

A command runs at once as far as the input goes. If bits are missing it stops in the middle, stays busy, and goes on when
a register is written that brings more. Transfers are part of the chip: they move the registers of their channel along,
because the library works out from `D4_MADR`, `D4_QWC` and `IPU_BP` where the chip has stopped.

## Build and test

The chip is built with the runtime. Its own tests are one program, `ps2xTest/src/ipu/chip.cpp`. In the top folder of the repository:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
    cmake --build build --config Release --target ps2_ipu_chip_test
    ctest --test-dir build/ps2xTest -C Release -R ps2_ipu_chip_test --output-on-failure

The tests contain a small encoder and need no data of the game. They compare the code tables and both scans with a second
copy of those in the specification, decode 6,000 random macroblocks in all modes and compare them with its formulas,
compare whole slices with single macroblocks, give the input in pieces, take the output late, stop and restart the stream
the way the library does, and check the error paths and the colours.

## What is certain, and what is not

The game's own library was run with this chip on all 22 movies of the American disc, 49,540 pictures, and compared with
FFmpeg's decoder with its floating-point transform. No sample differs by more than 1, eight in a million differ at all, and that
does not grow along a group of pictures: the two transforms round a value next to a half differently. The movies use both
scans, frame and field transforms, and 10 bits for DC values. MPEG-1, other precisions, matrices in the stream and the
even scale were checked in the same way with streams made by FFmpeg's encoder.

Nothing here was compared with a console. Not known are:

- the exact rounding of the console's transform. This one gives the exact value, rounded. A console may differ by 1.
- whether the console makes the sum of the coefficients odd, as MPEG-2 asks for. This chip does, PCSX2 does not.
- whether the matrix belongs to places in the block also with the alternate scan. The specification says so, and the
  movies come out right with it. PCSX2 goes by the order of the scan.
- how long a command takes. Here it takes no time.
- a second command while one is running, codes that are not a command, and colours that are equally near in `PACK`.

Not included: stall control between two DMA channels.

There is a trap for comparisons: the library's routine for the average of two predictions, when the second one lies between
pixels in both directions, rounds down too often in all rows but the first. One sample in eight is then lower by 1 than
the specification says. That is the game's code, not the chip. The movies of the disc never use it.

## Credits

- [ps2tek](https://psi-rockin.github.io/ps2tek/) by PSI: the registers and commands, the meaning of `IPU_BP`, the flag in
  `IPU_TOP`, what `IPU_CMD` shows before the first code is asked for, and when a reset raises an interrupt.
- [PCSX2](https://github.com/PCSX2/pcsx2) by the PCSX2 Dev Team (GPL-3.0-or-later; `IPU/IPU_MultiISA.cpp`, which is based on
  mpeg2dec by Aaron Holtzman and Michel Lespinasse, GPL-2.0-or-later, `IPU/IPU.cpp`, `IPU/IPUdither.cpp`,
  `IPU/yuv2rgb.cpp`). Its code was read and none was copied. Taken over as facts: the length of a code in the upper half of
  the result, the numbers for filling and escape, the search for a start code after a macroblock, what a reset clears, the
  factors of the colour conversion, the dither matrix and where it is added, and the nearest colour of `PACK`.
- ISO/IEC 13818-2 and 11172-2: codes, scans, scales, and all arithmetic up to the samples.
