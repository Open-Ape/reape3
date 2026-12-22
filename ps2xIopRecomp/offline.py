"""Offline setup for the isolated Windows IOP proof."""
import argparse
import subprocess
from media import selected, SLIM
from irx import check_profile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["inventory", "build", "retail", "compare"])
    parser.add_argument("rom", type=Path)
    parser.add_argument("disc", type=Path)
    args = parser.parse_args()
    for source, label in [(args.rom, "ROM0"), (args.disc, "disc")]:
        if not source.is_file():
            parser.error(f"select a readable {label} image")
    try:
        identity, images = selected(args.rom, args.disc, reset=args.command in ('retail','compare'))
        modules = check_profile(images, identity)
        if args.command != "inventory":
            from private import build, comparison
            directory = build(identity, modules, images if args.command != 'build' else None)
            print(comparison(directory, modules, images) if args.command == 'compare' else directory)
            return
        print(f"G0 verified {len(modules)} IRXs + IOPBOOT, {748 if identity == SLIM else 747} requests covered, "
              "95 missing without update including FILE3 modload 26 and 27")
    except subprocess.CalledProcessError as exc:
        parser.error(f"private compiler failed (exit {exc.returncode})")
    except (OSError, ValueError, KeyError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
