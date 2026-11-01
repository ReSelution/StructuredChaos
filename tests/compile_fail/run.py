#!/usr/bin/env python3
"""What must not compile, which no test in a program can say.

Compiles cases.cpp once per case with the flags of the tests, and wants each case
to fail with its message, to pass where it says ok, with no warning from our code, or
to pass with a warning where it says warn: and the message. Takes the build directory.
A wrong include in cases.cpp fails every case with the wrong message, not silently.
"""

import json
import pathlib
import re
import shlex
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

HERE = pathlib.Path(__file__).resolve().parent
CASES = HERE / "cases.cpp"


def flags_of_tests(build: pathlib.Path) -> list[str]:
    commands = json.loads((build / "compile_commands.json").read_text())
    entry = next(each for each in commands if each["file"].endswith("test_save.cpp"))
    words = shlex.split(entry["command"])
    kept = []
    skip = False
    for word in words:
        if skip:
            skip = False
        elif word in ("-MQ", "-MF", "-o", "-c"):
            skip = True
        elif word != "-MD" and not word.endswith("test_save.cpp"):
            kept.append(word)
    return kept


def run(build: pathlib.Path, flags: list[str], name: str, wanted: str) -> str | None:
    done = subprocess.run(
        [*flags, "-fsyntax-only", "-fno-color-diagnostics", f"-DCASE_{name}", str(CASES)],
        cwd=build,
        capture_output=True,
        text=True,
    )
    if wanted == "ok":
        if done.returncode != 0:
            return f"{name}: should compile:\n{done.stderr[:2000]}"
        if "sc::ecs:" in done.stderr:
            return f"{name}: should compile without a word:\n{done.stderr[:2000]}"
        return None
    if wanted.startswith("warn:"):
        message = wanted.removeprefix("warn:").strip()
        if done.returncode != 0:
            return f"{name}: should compile, with a warning:\n{done.stderr[:2000]}"
        return None if message in done.stderr else f"{name}: no warning: {message}"
    if done.returncode == 0:
        return f"{name}: compiles, but should fail with: {wanted}"
    if wanted not in done.stderr:
        return f"{name}: fails, but not with: {wanted}\n{done.stderr[:2000]}"
    return None


def main() -> int:
    build = pathlib.Path(sys.argv[1])
    flags = flags_of_tests(build)
    cases = re.findall(r"^// CASE (\w+) \| (.+)$", CASES.read_text(), re.MULTILINE)
    assert cases, "no cases found"
    with ThreadPoolExecutor(max_workers=4) as pool:
        results = list(pool.map(lambda case: run(build, flags, *case), cases))
    failures = [each for each in results if each is not None]
    for failure in failures:
        print(failure)
    print(f"{len(cases) - len(failures)} of {len(cases)} as expected")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
