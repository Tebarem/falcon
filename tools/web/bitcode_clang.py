"""Emscripten's clang for bitcode an older LLVM wrote (NativeAOT-LLVM's): bitcode_clang.py <x.bc> <clang's other arguments>

Clang refuses a module whose data layout isn't its own. Emscripten's has since gained what it says of types managed code has
none of, so the bitcode is linked into an empty module, which has the layout clang wants, and compiled as that.
"""
import os
import pathlib
import subprocess
import sys

bitcode, arguments = sys.argv[1], sys.argv[2:]
clang = pathlib.Path(os.environ["EMSDK"]) / "upstream" / "bin" / ("clang.exe" if os.name == "nt" else "clang")
empty = pathlib.Path(bitcode + ".c")
empty.write_text("")
sys.exit(subprocess.run([str(clang), *arguments, "-pthread", "-Wno-linker-warnings", str(empty), "-Xclang", "-mlink-bitcode-file",
                         "-Xclang", bitcode]).returncode)
