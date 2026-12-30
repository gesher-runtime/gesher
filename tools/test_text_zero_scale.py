#!/usr/bin/env python3
"""Run the pinned HarfBuzz and minikin font extents after a text size of 0 (#1000).

minikin's per-locale extents (FontCollection.cpp extentFontMetrics) used to set
the paint's size on the font's shared HarfBuzz base font. A size of 0 left the
base at scale 0, and the next measurement through one of its sub-fonts divided
by it: HarfBuzz's parent_scale_*_distance. arm64 integer division by zero gives
0, x86-64 traps (SIGFPE), so Gesher crashed where Android does not.

This builds the patched sources as tools/fetch-aosp.sh leaves them in
--aosp-dir: HarfBuzz whole (src/harfbuzz.cc), and extentFontMetrics taken from
the patched FontCollection.cpp, next to the unpatched one for comparison. It
measures Noto Sans Hebrew and the Noto Sans Devanagari UI variable font from
the same checkout:

  * HarfBuzz patch 0001: a sub-font of a zero-scale parent measures 0, and
    the unpatched minikin's size 0, then a sub-font measurement, no longer
    traps;
  * minikin patch 0002: the same sequence does not trap and leaves the shared
    fonts' scale alone;
  * minikin patch 0002 measures exactly as the unpatched code did, size by
    size on fresh fonts and through a run of sizes, 0 among them, on one font
    chain. Neither font has a BASE table, from which alone minikin takes
    these extents, so the test serves each a small one for hebr; the variable
    font's has Device tables that read the wght variation and the ppem.

--negative-control also builds unpatched HarfBuzz and requires the two crash
paths to die of SIGFPE (x86-64 only; elsewhere the division does not trap),
and the patched minikin to survive the same sequence on it.
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import platform
import shlex
import shutil
import signal
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
HB_PATCH = ROOT / "patches/external/harfbuzz_ng/0001-zero-parent-scale.patch"
MINIKIN_PATCH = ROOT / "patches/frameworks/minikin/0002-sized-extent-font.patch"
FIXTURE = ROOT / "tests/text-extent"
VARIABLE_FONT = "external/noto-fonts/notosansdevanagariui/NotoSansDevanagariUI-VF.ttf"
SIGNATURE = "void extentFontMetrics(const HbFontUniquePtr& hbFont, const MinikinFont& font,"
# libharfbuzz_ng's defines (external/harfbuzz_ng/Android.bp), without ICU. Its
# -Werror is for Soong's clang; the host compiler's warnings are not this test's.
HB_FLAGS = ["-DHAVE_OT", "-DHAVE_PTHREAD", "-DHB_NO_PRAGMA_GCC_DIAGNOSTIC"]


def run(command: list[str], **kwargs) -> subprocess.CompletedProcess:
    return subprocess.run(command, check=True, timeout=900, **kwargs)


def require_applied(project: Path, patch: Path) -> None:
    """The checkout must hold exactly this patch, as tools/fetch-aosp.sh applies it."""
    result = subprocess.run(["git", "apply", "--reverse", "--check", str(patch)], cwd=project,
                            capture_output=True, text=True)
    if result.returncode:
        raise SystemExit(f"{patch.relative_to(ROOT)} is not applied in {project}; run tools/fetch-aosp.sh\n"
                         + result.stderr)


def unpatched(project: Path, relative: str, patch: Path, work: Path) -> Path:
    """A copy of one patched file with the patch taken back out."""
    copy = work / relative
    copy.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(project / relative, copy)
    run(["git", "apply", "--reverse", str(patch)], cwd=work)
    return copy


def function(source: str) -> str:
    start = source.index(SIGNATURE)
    end = source.index("\n}\n", start) + 3
    return source[start:end]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--aosp-dir", type=Path, default=Path(os.environ.get("AOSP_DIR", ROOT / "third_party/aosp")))
    parser.add_argument("--cxx", default=os.environ.get("CXX", "c++"))
    parser.add_argument("--sanitize", action="store_true", help="ASan/UBSan for the patched build")
    parser.add_argument("--negative-control", action="store_true",
                        help="also build unpatched HarfBuzz: both crash paths must die of SIGFPE, "
                             "and patched minikin must survive them")
    args = parser.parse_args()
    aosp = args.aosp_dir.resolve()
    harfbuzz = aosp / "external/harfbuzz_ng"
    minikin = aosp / "frameworks/minikin"
    fonts = sorted((aosp / "external/noto-fonts/notosanshebrew/font").glob("*/NotoSansHebrew-Regular.ttf"))
    if not fonts:
        raise SystemExit(f"no NotoSansHebrew-Regular.ttf under {aosp}; run tools/fetch-aosp.sh")
    font = fonts[-1]
    variable_font = aosp / VARIABLE_FONT
    if not variable_font.is_file():
        raise SystemExit(f"no {VARIABLE_FONT} under {aosp}; run tools/fetch-aosp.sh")
    require_applied(harfbuzz, HB_PATCH)
    require_applied(minikin, MINIKIN_PATCH)
    cxx = shlex.split(args.cxx)
    with tempfile.TemporaryDirectory(prefix="gesher-text-zero-scale-") as directory:
        work = Path(directory)
        collection = "libs/minikin/FontCollection.cpp"
        patched_source = (minikin / collection).read_text()
        original_source = unpatched(minikin, collection, MINIKIN_PATCH, work / "minikin").read_text()
        template = (FIXTURE / "extent_host.h.in").read_text()
        (work / "extent_host.h").write_text(
            template.replace("@ORIGINAL@", function(original_source)).replace("@PATCHED@", function(patched_source)))

        variants = [("patched", harfbuzz / "src", 1)]
        if args.negative_control:
            if platform.machine().lower() not in ("x86_64", "amd64"):
                print(f"Negative control skipped: integer division by zero does not trap on {platform.machine()}.")
            else:
                unpatched(harfbuzz, "src/hb-font.hh", HB_PATCH, work / "harfbuzz")
                original = work / "harfbuzz-original/src"
                shutil.copytree(harfbuzz / "src", original)
                shutil.copyfile(work / "harfbuzz/src/hb-font.hh", original / "hb-font.hh")
                variants.append(("original", original, 0))
        for label, source, patched in variants:
            # The negative control must reach the trap: no sanitizer reports it first.
            flags = ["-O1", "-g", "-fno-omit-frame-pointer"]
            if args.sanitize and patched:
                flags += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
            library = work / f"harfbuzz-{label}.o"
            run(cxx + flags + ["-std=c++17"] + HB_FLAGS + ["-I", str(source), "-c",
                str(source / "harfbuzz.cc"), "-o", str(library)])
            executable = work / f"zero_scale_test-{label}"
            run(cxx + flags + ["-std=c++20", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-I", str(source), "-I", str(minikin / "include"), "-I", str(work),
                str(FIXTURE / "zero_scale_test.cc"), str(library), "-pthread", "-o", str(executable)])
            fonts_args = [str(executable), str(font), str(variable_font)]
            if patched:
                run(fonts_args + ["check"])
                continue
            # Unpatched HarfBuzz: both crash paths trap, and minikin patch 0002 alone avoids them.
            for mode, want in (("backstop", -signal.SIGFPE), ("sequence-original", -signal.SIGFPE),
                               ("sequence-patched", 0)):
                result = subprocess.run(fonts_args + [mode], capture_output=True, text=True, timeout=60)
                if result.returncode != want:
                    raise RuntimeError(f"unpatched HarfBuzz, {mode}: exit {result.returncode}, want {want}:\n"
                                       f"{result.stdout}\n{result.stderr}")
                if want:
                    print(f"Unpatched HarfBuzz, {mode}: SIGFPE, as Gesher 0.4.5 crashed in #1000.")
                else:
                    print(f"Unpatched HarfBuzz, {mode}: exit 0, minikin patch 0002 alone avoids the trap.")
        print(f"Text zero-scale contracts passed with {font.relative_to(aosp)} and {VARIABLE_FONT}.")


if __name__ == "__main__":
    main()
