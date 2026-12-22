"""Build isolated G1 and retail proofs in a per-user, per-input private directory."""
import hashlib
import os
import re
from pathlib import Path
import subprocess
import sys
import tempfile

from emit import emit
from irx import parse
from media import DISC, require

ROOT = Path(__file__).resolve().parent
IOP = ROOT.parent / "ps2xIOP"
DEVICES = IOP / "src/emulator/devices"
CARD = [DEVICES / "ps2_card.cpp", DEVICES / "magic_gate.cpp"]
HARDWARE = [ROOT / x for x in ("machine.cpp", "mapping.cpp", "bus.cpp", "memory.cpp")] + CARD
sys.path.insert(0, str(ROOT / "tests"))
from boot import bootstrap, client

MODULES = ["SYSMEM", "LOADCORE", "EXCEPMAN", "INTRMANI", "SIFMAN"]
FLAGS = ["/nologo", "/std:c++20", "/EHsc", "/W4", "/WX", "/MD", "/O2", "/bigobj"]


def fingerprint(identity, modules):
    compiler = subprocess.run(["cl"], capture_output=True, check=True,
                              env={k:v for k,v in os.environ.items() if k.upper() not in ("CL", "_CL_")})
    digest = hashlib.sha256((identity+DISC+"x64-iop-v1"+str(FLAGS)).encode())
    digest.update(compiler.stderr)
    for path in sorted(ROOT.rglob("*")):
        if path.suffix in (".cpp", ".hpp", ".py"):
            digest.update(path.relative_to(ROOT).as_posix().encode())
            digest.update(path.read_bytes())
    for module in modules:
        digest.update(module.source.digest.encode())
    for path in (*CARD, DEVICES/"ps2_card.h", DEVICES/"magic_gate.h", DEVICES/"mechacon.h",
                 IOP/"include/ps2x/iop/card_store.h"):
        digest.update(path.read_bytes())
    return digest.hexdigest()


def generate(directory, modules, key, names, identity):
    sources, inputs, declared = [], [], []
    for name, module in zip(names, modules, strict=True):
        src = module.source
        authored = src.group == "test"
        path = directory / (name + ".cpp")
        code = emit(module, name, key)
        if name == "EXCEPMAN" and "RESET" in names:
            from retail import vectors
            code += emit(vectors(module), "VECTORS", key)
            declared.append("extern const Image VECTORS;")
        path.write_text(code)
        sources.append(path)
        declared.append(f"extern const Image {name};")
        fixture = "{}"
        if authored:
            fixture = name + "_bytes"
            declared.append(f"static constexpr unsigned char {fixture}[] = {{"
                            + ",".join(map(str, src.data)) + "};")
        inputs.append(f'{{{name}, "{src.group}", {src.offset}u, {len(src.data)}, '
                      f'{module.load}, "{src.digest}", {fixture}}}')
    listing = '\n'.join(declared)
    rows = ',\n'.join(inputs)
    (directory / "inputs.hpp").write_text(f"""
namespace iop {{
{listing}
inline constexpr char buildKey[] = "{key}";
inline constexpr char romHash[] = "{identity}";
inline constexpr char discHash[] = "{DISC}";
inline const Input inputs[] = {{
{rows}
}};
}}
""")
    return sources


def audit(link_map, expected):
    direct = set()
    for item in re.findall(r"\s(\S+[.]obj)\s*$", link_map, re.M | re.I):
        library, sep, _ = item.partition(":")
        if sep:
            require(library.lower() in {"msvcrt", "msvcprt", "vcruntime", "ucrt"},
                    "unexpected archive")
        else:
            direct.add(item.lower())
    require(direct == {name.lower() for name in expected}, "unexpected object set")
    require(not any(x in link_map for x in ("IopCpuCore", "IopEmulator", "iop_rpc", "iop_kernel",
            "iop_imports", "loadHle", "IopRpcBridge", "iop_module_loader")), "unexpected reference link")


def retail_names(modules):
    # The update can replace a ROM module with the same guest name.
    return [("UPD_" if m.source.group == "update" else "") + m.source.name for m in modules]


def build(identity, modules, images=None):
    require(os.environ.get("VSCMD_ARG_TGT_ARCH", "x64") == "x64", "use x64 Native Tools")
    if images is None:
        selected = [next(m for m in modules if m.source.name == name and
                         m.source.group == ("rom" if name in ("EXCEPMAN", "INTRMANI") else "update"))
                    for name in MODULES]
        selected += [parse(client()), parse(bootstrap(*selected[:2]))]
        names = [*MODULES, "CLIENT", "BOOT"]
        main = "g1"
    else:
        from retail import profile
        selected = profile(images, modules)
        names = retail_names(selected)
        main = "retail_boot"
    key = fingerprint(identity, selected)
    private = Path(os.environ["LOCALAPPDATA"]).resolve() / "reape3" / "private-builds"
    require(not private.resolve().is_relative_to(ROOT.parent), "private output inside checkout")
    private.mkdir(parents=True, exist_ok=True)
    destination = private / key
    manifest = key+"\n"+"\n".join(m.source.digest for m in selected)
    units = [*HARDWARE, ROOT / f"tests/{main}.cpp"]
    expected = {unit.stem+".obj" for unit in units} | {name+".obj" for name in names}
    if destination.exists():
        require((destination / "manifest.txt").read_text() == manifest, "stale private manifest")
        audit((destination / "strict.map").read_text(errors="replace"), expected)
        require((destination / "reape3-strict.exe").is_file(), "incomplete private build")
        return destination
    stage = Path(tempfile.mkdtemp(prefix="stage-", dir=private))
    if images is not None:
        from ee_client import kernel_test
        firmware = {s.name: s for s in images if s.group == "rom"}
        (stage / "ee_kernel.hpp").write_text(kernel_test(firmware, identity))
    sources = generate(stage, selected, key, names, identity)
    env = {k: v for k, v in os.environ.items() if k.upper() not in {"CL", "_CL_", "LINK", "_LINK_"}}
    env.update(TMP=str(stage), TEMP=str(stage))
    subprocess.run(["cl", *FLAGS, "/MP4", "/I"+str(ROOT), "/I"+str(IOP/"include"), "/I.", *units, *sources,
                    "bcrypt.lib", "/Fe:reape3-strict.exe", "/link", "/MAP:strict.map", "/MACHINE:X64"],
                   cwd=stage, env=env, check=True, stdout=sys.stderr)
    link_map = (stage / "strict.map").read_text(errors="replace")
    audit(link_map, expected)
    (stage / "manifest.txt").write_text(manifest)
    stage.rename(destination)
    return destination


def comparison(directory, modules, images):
    """Separate development test. Never add the interpreter to a strict link."""
    from retail import profile
    names = retail_names(profile(images, modules))
    objects = [p.stem+".obj" for p in HARDWARE] + [n+".obj" for n in names]
    env = {k: v for k, v in os.environ.items() if k.upper() not in {"CL", "_CL_", "LINK", "_LINK_"}}
    env.update(TMP=str(directory), TEMP=str(directory))
    subprocess.run(["cl", *FLAGS, "/I"+str(ROOT), "/I"+str(IOP/"include"), "/I.", ROOT/"tests/compare.cpp",
                    ROOT.parent/"ps2xIOP/src/emulator/core/iop_cpu.cpp", *objects,
                    "bcrypt.lib", "/Fe:compare.exe", "/link", "/MAP:compare.map", "/MACHINE:X64"],
                   cwd=directory, env=env, check=True, stdout=sys.stderr)
    return directory/"compare.exe"
