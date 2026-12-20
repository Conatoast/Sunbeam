#!/usr/bin/env python3
"""Bake src/shaders/window_poof.frag into src/sunbeam_window_poof_qsb.h via Qt 6 qsb."""

import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SHADER_SRC = ROOT / "src" / "shaders" / "window_poof.frag"
HEADER_OUT = ROOT / "src" / "sunbeam_window_poof_qsb.h"


def find_qsb() -> str:
    for candidate in (shutil.which("qsb"), shutil.which("qsb6"), "/usr/lib/qt6/bin/qsb"):
        if candidate and Path(candidate).is_file():
            return candidate
    raise FileNotFoundError("Qt 6 qsb tool not found (checked PATH and /usr/lib/qt6/bin/qsb)")


def main() -> int:
    qsb = find_qsb()
    with tempfile.TemporaryDirectory() as tmp:
        qsb_path = Path(tmp) / "window_poof.frag.qsb"
        cmd = [qsb, "--qt6", "-o", str(qsb_path), str(SHADER_SRC)]
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            sys.stderr.write(f"qsb failed ({res.returncode}):\n{res.stdout}\n{res.stderr}\n")
            return res.returncode
        data = qsb_path.read_bytes()

    if not data:
        sys.stderr.write("qsb produced an empty shader pack\n")
        return 1

    lines = [
        "/**",
        " * @file src/sunbeam_window_poof_qsb.h",
        " * @brief Auto-generated Qt 6 Shader Baker (.qsb) payload for src/shaders/window_poof.frag.",
        " * Regenerate with: python3 tools/bake_window_poof_shader.py",
        " */",
        "#pragma once",
        "",
        "#include <cstddef>",
        "",
        "namespace sunbeam::cursor_fx {",
        "  inline constexpr unsigned char k_window_poof_frag_qsb[] = {",
    ]
    for i in range(0, len(data), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in data[i : i + 16])
        lines.append(f"    {chunk},")
    lines.extend([
        "  };",
        "  inline constexpr std::size_t k_window_poof_frag_qsb_size = sizeof(k_window_poof_frag_qsb);",
        "}  // namespace sunbeam::cursor_fx",
        "",
    ])
    HEADER_OUT.write_text("\n".join(lines), encoding="utf-8")
    print(f"Baked {SHADER_SRC.name} -> {HEADER_OUT.name} ({len(data)} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
