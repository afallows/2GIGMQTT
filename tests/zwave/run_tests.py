"""Builds and runs the host tests for the Zwave*.cpp files.

Run with: python tests/zwave/run_tests.py
Needs Visual Studio with the C++ tools. Build output goes to a temporary
directory. The checksums of the test records are made here with Python's own
CRC, so the C++ code is never checked against itself.
"""

import binascii
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
TEST_SOURCE = HERE / "test_zwave.cpp"
SERVICE_TEST = HERE / "test_service.cpp"
SOURCES = ["ZwaveRecord.cpp", "ZwaveDevices.cpp", "ZwaveCommand.cpp"]
SERVICE_SOURCES = ["ZwaveControl.cpp", "ZwaveService.cpp", "ZwavePublisher.cpp"]
BRIDGE_TEST = HERE / "test_bridge.cpp"
# Part of the sketch, built against the small Arduino stand-in in host/.
BRIDGE_SOURCES = [
    "PanelBridge.cpp", "MqttService.cpp", "Gc2ConsoleParser.cpp",
    "Gc2State.cpp", "ZoneMemory.cpp", "ZoneVocabulary.cpp",
]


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


def compile_command(
    name: str, sources: list[Path], include: Path, warnings: str = "/W4 /WX"
) -> str:
    return (
        f"cl /nologo /std:c++17 {warnings} /EHsc /Zi /fsanitize=address"
        " /D_CRT_SECURE_NO_WARNINGS"
        f' /I"{ROOT}" /I"{include}" /Fe:{name}.exe '
        + " ".join(f'"{source}"' for source in sources)
        + f" && .\\{name}.exe\n"
    )


def check_payloads(path: Path) -> None:
    """Every published object must be JSON without repeated keys."""

    def unique(pairs: list) -> dict:
        assert len({key for key, _ in pairs}) == len(pairs), pairs
        return dict(pairs)

    lines = set(path.read_text(encoding="utf-8").splitlines())
    for line in lines:
        json.loads(line, object_pairs_hook=unique)
    print(f"{len(lines)} different payloads are valid JSON")


def build_and_run(build: Path, vcvars: Path, command: str) -> tuple[int, str]:
    """Every part has its own directory, as they share object names."""
    build.mkdir()
    script = build / "build.bat"
    # The sanitizer's DLL is only on the path inside this environment, so the
    # same script also runs the tests.
    script.write_text(
        f'@echo off\ncall "{vcvars}" >nul 2>nul || exit /b 1\n{command}',
        encoding="mbcs",
    )
    result = subprocess.run(
        ["cmd", "/c", str(script)], cwd=build, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, text=True, errors="replace",
    )
    return result.returncode, result.stdout


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="zwave_tests_") as name:
        root = Path(name)
        write_vectors(root / "zwave_vectors.h")
        sources = [ROOT / source for source in SOURCES]
        service = [ROOT / source for source in SERVICE_SOURCES]
        bridge = [ROOT / source for source in BRIDGE_SOURCES]
        commands = {
            "zwave": compile_command(
                "test_zwave", [TEST_SOURCE, *sources], root
            ),
            "service": compile_command(
                "test_service", [SERVICE_TEST, *sources, *service], root
            ),
            "bridge": compile_command(
                "test_bridge",
                [BRIDGE_TEST, *sources, *service, *bridge],
                HERE / "host",
                "/W3 /wd4267",
            ),
        }
        vcvars = find_vcvars()
        failed = 0
        with ThreadPoolExecutor() as pool:
            parts = [
                pool.submit(build_and_run, root / part, vcvars, command)
                for part, command in commands.items()
            ]
            for part in parts:
                code, output = part.result()
                print(output, end="", flush=True)
                failed += code != 0
        if not failed:
            check_payloads(root / "service" / "payloads.txt")
        return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
