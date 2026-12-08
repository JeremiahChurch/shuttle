#!/usr/bin/env python3
"""Compile and run the frame's production geometry without launching a browser.

Usage: test-agent-viewport-frame-geometry.py /path/to/synced/src/out/Build
Uses that build's compiler, flags and libraries read-only, with this worktree's
headers first. The build must already contain contents_web_view and geometry.
"""

import argparse
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build_dir", type=Path)
    options = parser.parse_args()
    out = options.build_dir.resolve()
    src = Path(__file__).resolve().parents[3]
    ninja = shutil.which("ninja")
    if not ninja:
        parser.error("ninja must be on PATH (add depot_tools)")
    template = "../../chrome/browser/ui/views/frame/contents_web_view.cc"
    result = subprocess.run(
        [ninja, "-C", str(out), "-t", "commands",
         "obj/chrome/browser/ui/views/frame/contents_web_view/contents_web_view.o"],
        check=True, capture_output=True, text=True, errors="replace")
    command = next(line for line in reversed(result.stdout.splitlines())
                   if f" -c {template} " in line)
    flags = shlex.split(command)
    # Build scripts may wrap the compiler in a cache. Do not start that cache.
    while Path(flags[0]).name in ("ccache", "sccache"):
        flags.pop(0)
    with tempfile.TemporaryDirectory(prefix="shuttle-viewport-test-") as temp:
        obj = Path(temp) / "geometry_test.o"
        binary = Path(temp) / "geometry_test"
        args = [flags[0], "-I" + str(src)]
        index = 1
        while index < len(flags):
            flag = flags[index]
            if flag in ("-o", "-MF"):
                index += 2
                continue
            if flag == "-MMD":
                index += 1
                continue
            if flag.startswith("-fcrash-diagnostics-dir="):
                flag = "-fcrash-diagnostics-dir=" + temp
            if flag == template:
                flag = str(src / "tools/shuttle/tests/agent_viewport_frame_geometry_test.cc")
            args.append(flag)
            index += 1
        subprocess.run([*args, "-o", str(obj)], cwd=out, check=True)
        sysroot = [flag for flag in flags if flag.startswith("--sysroot=")]
        subprocess.run(
            [flags[0], *sysroot, "-fuse-ld=lld", "-nostdlib++",
             "-Wl,--gc-sections", str(obj),
             "obj/ui/gfx/geometry/libgeometry.a",
             "obj/buildtools/third_party/libc++/libc++.a",
             "obj/buildtools/third_party/libc++abi/libc++abi.a",
             "-lpthread", "-ldl", "-lm", "-o", str(binary)],
            cwd=out, check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()
