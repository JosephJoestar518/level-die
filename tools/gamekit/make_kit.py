"""The headers a player's PC compiles the game's code with: the project's own macros over a small stand-in for the runtime.

The generated code needs the processor's registers (R5900Context) and nine calls into the program. This writes them to
<out>/include from the real headers, so there is one source for both:

    python -I tools/gamekit/make_kit.py <out folder>
"""
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
HERE = Path(__file__).resolve().parent
REAL = ROOT / "runtime" / "ps2xRuntime" / "include"


def context():
    text = (REAL / "ps2_runtime.h").read_text(encoding="utf-8")
    body = text[text.index("struct alignas(16) R5900Context"):]
    return body[:body.index("    R5900Context()")].rstrip() + "\n};\n"


def main():
    out = Path(sys.argv[1]) / "include"
    shutil.copytree(HERE / "include", out, dirs_exist_ok=True)
    (out / "r5900_context.inl").write_text(context(), encoding="utf-8", newline="\n")
    shutil.copy2(REAL / "ps2_runtime_macros.h", out)
    memory = (REAL / "runtime" / "ps2_memory.h").read_text(encoding="utf-8")
    names = re.findall(r"^(?:inline |static )*constexpr uint32_t PS2_\w+ *=[^;]*;", memory, re.M)
    (out / "ps2_memory_map.inl").write_text("\n".join(names) + "\n", encoding="utf-8", newline="\n")
    shutil.copy2(REAL / "runtime" / "ps2_vu1.h", out)
    for name in ("ps2_vu1_detail.h", "ps2_vu1_impl.inl"):
        shutil.copy2(REAL.parent / "src" / "lib" / "vu" / name, out)
    address = (REAL / "runtime" / "ps2_address.h").read_text(encoding="utf-8")
    (out / "ps2_address.inl").write_text(re.sub(r'#include "[^"]+"\n', "", address), encoding="utf-8", newline="\n")
    (out / "godhand").mkdir(exist_ok=True)
    shutil.copy2(ROOT / "src" / "godhand" / "module_registry.h", out / "godhand")
    shutil.copy2(HERE / "support.cpp", out.parent)
    print(out)


if __name__ == "__main__":
    main()
