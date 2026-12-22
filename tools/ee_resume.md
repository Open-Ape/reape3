# Checking static EE resume entries

Use this only with the private US runner, its recovered source folders
and the matching SCUS executable. Keep the executable, exported symbols
and generated sources private. The runner never reads these inputs to
generate code at runtime.

## Preparing the inputs

In Ubuntu, run the matching decompilation's base ROM check. Then export
the function boundaries from its split assembly. Set `TOOLS` to this
checkout's tools directory and `PRIVATE` to a private staging directory.

```sh
python3 tools/check_baserom.py
python3 "$TOOLS/ee_resume.py" symbols asm/1000.s "$PRIVATE/names.json"
```

Build the offline `ee_resume` executable from the configured native tree.
It uses the existing EE decoder and generator. From the recompilation
checkout, set `$build`, `$elf`, `$names`, `$compiler` and `$out` to the
build directory, executable under test, exported JSON, native tool and
a fresh private output directory, respectively.

```powershell
cmake --build $build --config Release --target ee_resume
python -B tools/ee_resume.py audit $elf $names
python -B tools/ee_resume.py generate $elf $names $compiler $out
python -B tools/ee_resume.py verify $elf $names $compiler $out
cmake -S . -B $build "-DPS2X_EE_RESUME_DIR=$out"
cmake --build $build --config Release --target ps2EntryRunner
```

The default output location used by CMake is the ignored directory
`ps2xRuntime/src/runner/ee-resume`. A different location selected with
`PS2X_EE_RESUME_DIR` must also remain outside version control. Reconfigure
after installing the supplement. Generate into a fresh directory and
verify again after changing any input or the recompiler.

## What the checks cover

* `audit` examines the original registration unit, including recovered
  entries. It exits with status 1 for missing targets or out-of-bounds
  writes even when a supplement is installed. This is the baseline.
* The scanner compares emitted instruction comments to the verified ELF
  and requires each original entry to match a function start or an exact
  switch case and label. It collects direct destinations, link returns,
  syscall continuations, split function starts and every aligned data
  word pointing into EE text. The last set includes vtables, jump tables
  and some integers that happen to look like pointers. PC zero is reserved.
* `generate` expands the dense table to the verified end of text, preserves
  its initializers and fills only vacant slots. Each new block ends at
  another known entry and keeps a branch with its delay slot. Unsupported
  translation fails generation. The supplement replaces only the original
  registration unit in the existing unity groups.
* `verify` recomputes the audit, regenerates to temporary storage and
  compares the complete file set byte for byte. Use the same host platform
  for both operations. The private runner's lighter `bounds` pre-link check
  requires a bounded registry, checks the original source and rejects
  duplicate or colliding additions. It needs Python 3 and no game image.
* Computed targets assembled at runtime can still fall outside the
  statically discovered set. The runtime reports a missing PC and stops by
  default. A complete audit does not demonstrate reachability or gameplay
  correctness at every target.
