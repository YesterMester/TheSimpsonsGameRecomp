#!/usr/bin/env python3
"""Compare the production culling hooks with the game's generated routines."""
import argparse
from pathlib import Path
import resource
import subprocess

from camera_input_check import ROOT, selected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--cxx", default=str(ROOT / "tools/clang20/bin/clang++"))
    args = parser.parse_args()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    generated = ROOT / "simpsons/generated/default"
    original = output / "original-culling.cpp"
    source = '#include "simpsons_init.h"\n'
    for unit, names in [(13, ["sub_823F1B08"]),
                        (36, ["sub_826A95E0", "sub_826A74C0", "sub_82698088", "sub_8269C900"]),
                        (65, ["__savegprlr_25", "__restgprlr_25"])]:
        source += selected(generated / f"simpsons_recomp.{unit}.cpp", names) + "\n"
    # The reference LOD routine must call the reference sphere function too.
    original.write_text(source.replace("sub_823F1B08(ctx, base)", "__imp__sub_823F1B08(ctx, base)"))
    sdk = ROOT / "tools/rexglue-sdk"
    includes = [generated, ROOT / "simpsons/src", sdk / "include"]
    includes += [sdk / "thirdparty" / name for name in
                 ("simde", "fmt/include", "spdlog/include", "sdl3/include", "vulkan-headers/include")]
    exe = output / "culling-check"
    subprocess.run([args.cxx, "-std=c++23", "-O3", "-march=native", "-DSPDLOG_FMT_EXTERNAL",
                    *["-I" + str(path) for path in includes], original,
                    ROOT / "simpsons/src/culling.cpp", Path(__file__).with_suffix(".cpp"),
                    "-o", exe], check=True)
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
    subprocess.run([exe], check=True)


if __name__ == "__main__":
    main()
