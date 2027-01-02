"""Builds and runs the host tests for the Zwave*.cpp files.

Run with: python tests/zwave/run_tests.py
Needs Visual Studio with the C++ tools. Build output goes to a temporary
directory. The checksums of the test records are made here with Python's own
CRC, so the C++ code is never checked against itself.
"""

import binascii
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TEST_SOURCE = HERE / "test_zwave.cpp"
SOURCES = ["ZwaveRecord.cpp", "ZwaveDevices.cpp", "ZwaveCommand.cpp"]


def record(body: str) -> str:
    text = "ZWB1 " + body
    crc = binascii.crc_hqx(text.encode("latin-1"), 0xFFFF)
    return f"{text} *{crc:04X}"


def write_vectors(target: Path) -> None:
    """Writes one line for every ZR("...") in the test source."""
    assert binascii.crc_hqx(b"123456789", 0xFFFF) == 0x29B1
    source = TEST_SOURCE.read_text(encoding="ascii")
    bodies = sorted(set(re.findall(r'\bZR\(\s*"([^"\\]*)"', source)))
    rows = "".join(f'    {{"{body}", "{record(body)}"}},\n' for body in bodies)
    target.write_text(
        "static const struct { const char* body; const char* line; }"
        " kVectors[] = {\n" + rows + "};\n",
        encoding="ascii",
    )


def find_vcvars() -> Path:
    installer = Path(
        os.environ["ProgramFiles(x86)"],
        "Microsoft Visual Studio/Installer/vswhere.exe",
    )
    result = subprocess.run(
        [str(installer), "-latest", "-products", "*", "-property",
         "installationPath"],
        capture_output=True, text=True, check=True,
    )
    return Path(result.stdout.strip(), "VC/Auxiliary/Build/vcvars64.bat")


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="zwave_tests_") as name:
        build = Path(name)
        write_vectors(build / "zwave_vectors.h")
        sources = [TEST_SOURCE, *(ROOT / source for source in SOURCES)]
        script = build / "build.bat"
        # The sanitizer's DLL is only on the path inside this environment, so
        # the same script also runs the tests.
        script.write_text(
            "@echo off\n"
            f'call "{find_vcvars()}" >nul 2>nul || exit /b 1\n'
            "cl /nologo /std:c++17 /W4 /WX /EHsc /Zi /fsanitize=address"
            f' /I"{ROOT}" /I"{build}" /Fe:test_zwave.exe '
            + " ".join(f'"{source}"' for source in sources)
            + " || exit /b 1\n"
            ".\\test_zwave.exe\n",
            encoding="mbcs",
        )
        return subprocess.run(["cmd", "/c", str(script)], cwd=build).returncode


if __name__ == "__main__":
    sys.exit(main())
