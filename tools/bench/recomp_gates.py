#!/usr/bin/env python3
"""T0 static & build accuracy gates for TheSimpsonsGameRecomp.

Verifies:
  1. Compile flags on every recompiled CPU TU (simpsons_recomp.*.cpp) in
     compile_commands.json: -fno-strict-aliasing, -ffp-model=strict,
     and -ffp-contract=off.
  2. Monotonic defect ratchets against tools/bench/accuracy_metrics.json:
     - live REX_FATAL lines in simpsons/generated/default/
     - HandPatch / HAND PATCH occurrences in simpsons/generated/default/
     - files under simpsons/compat_win/
     - hardcoded /home/deck or /nix/store paths in tracked source/scripts
     - DECLARE_REX_FUNC vs simpsons/functions_patch.toml sync drift
  3. Optional XEX identity validation (extracted/default.xex SHA-256 & size).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import shlex
import subprocess
import sys

REQUIRED_RECOMP_FLAGS = (
    "-fno-strict-aliasing",
    "-ffp-model=strict",
    "-ffp-contract=off",
)

RECOMP_TU_RE = re.compile(r"simpsons_recomp\.\d+\.cpp$")
HAND_PATCH_RE = re.compile(r"HandPatch|HAND PATCH")
DECL_SUB_RE = re.compile(r"DECLARE_REX_FUNC\(\s*sub_([0-9A-Fa-f]{8})\s*\)")
TOML_ADDR_RE = re.compile(r'"0x([0-9A-Fa-f]{8})"\s*=')

HARDCODED_PATH_EXCLUDES = (
    "simpsons/re/",
    "simpsons/generated/",
    "tools/rexglue-sdk/thirdparty/",
    "tools/bench/recomp_gates.py",
)
HARDCODED_PATH_EXT_EXCLUDES = (".md", ".json", ".so", ".dll", ".exe", ".png", ".bin")


def measure_ratchets(repo: pathlib.Path) -> dict[str, int]:
    gen_dir = repo / "simpsons" / "generated" / "default"
    gen_files = sorted(gen_dir.glob("*.cpp")) + sorted(gen_dir.glob("*.h"))

    rex_fatal_live = 0
    hand_patch_occurrences = 0
    for path in gen_files:
        text = path.read_text(encoding="utf-8", errors="replace")
        hand_patch_occurrences += len(HAND_PATCH_RE.findall(text))
        for line in text.splitlines():
            stripped = line.strip()
            if (
                "REX_FATAL" in stripped
                and not stripped.startswith("//")
                and not stripped.startswith("/*")
                and not stripped.startswith("*")
            ):
                code = stripped.split("//", 1)[0]
                if "REX_FATAL" in code:
                    rex_fatal_live += 1

    compat_dir = repo / "simpsons" / "compat_win"
    compat_win_files = (
        sum(1 for p in compat_dir.rglob("*") if p.is_file())
        if compat_dir.exists()
        else 0
    )

    hardcoded_author_paths = count_hardcoded_paths(repo)

    init_cpp_text = (gen_dir / "simpsons_init.cpp").read_text(
        encoding="utf-8", errors="replace"
    )
    toml_text = (repo / "simpsons" / "functions_patch.toml").read_text(
        encoding="utf-8", errors="replace"
    )
    init_cpp_addrs = {m.upper() for m in DECL_SUB_RE.findall(init_cpp_text)}
    toml_addrs = {m.upper() for m in TOML_ADDR_RE.findall(toml_text)}

    return {
        "rex_fatal_live": rex_fatal_live,
        "hand_patch_occurrences": hand_patch_occurrences,
        "compat_win_files": compat_win_files,
        "hardcoded_author_paths": hardcoded_author_paths,
        "init_cpp_missing_from_toml": len(init_cpp_addrs - toml_addrs),
        "toml_missing_from_init_cpp": len(toml_addrs - init_cpp_addrs),
    }


def count_hardcoded_paths(repo: pathlib.Path) -> int:
    roots = ["simpsons", "tools", "launcher", "modkit", "android"]
    try:
        proc = subprocess.run(
            ["git", "-C", str(repo), "ls-files", "--", *roots],
            check=True,
            capture_output=True,
            text=True,
        )
        rel_paths = [p for p in proc.stdout.splitlines() if p]
    except (OSError, subprocess.CalledProcessError):
        rel_paths = []
        for root in roots:
            root_dir = repo / root
            if root_dir.exists():
                for p in root_dir.rglob("*"):
                    if p.is_file():
                        rel_paths.append(p.relative_to(repo).as_posix())

    count = 0
    for rel in rel_paths:
        rel_posix = rel.replace("\\", "/")
        if any(rel_posix.startswith(ex) or rel_posix == ex for ex in HARDCODED_PATH_EXCLUDES):
            continue
        if rel_posix.lower().endswith(HARDCODED_PATH_EXT_EXCLUDES):
            continue
        path = repo / rel_posix
        if not path.is_file():
            continue
        try:
            text = path.read_text(encoding="utf-8")
        except (OSError, UnicodeDecodeError):
            continue
        for line in text.splitlines():
            s = line.strip()
            if s.startswith("#") or s.startswith("//") or s.startswith("/*") or s.startswith("*"):
                continue
            if "/home/deck" in line or "/nix/store" in line:
                count += 1
    return count


def _split_command(cmd: str) -> list[str]:
    try:
        return shlex.split(cmd, posix=True)
    except ValueError:
        return cmd.split()


def check_compile_flags(build_dir: pathlib.Path, expected_min_tus: int = 90) -> list[str]:
    errors: list[str] = []
    cc_path = build_dir / "compile_commands.json"
    if not cc_path.is_file():
        return [f"Missing {cc_path} (configure with -DCMAKE_EXPORT_COMPILE_COMMANDS=ON)"]

    entries = json.loads(cc_path.read_text(encoding="utf-8"))
    recomp_entries = [
        e for e in entries if RECOMP_TU_RE.search(e.get("file", "").replace("\\", "/"))
    ]

    if len(recomp_entries) < expected_min_tus:
        errors.append(
            f"{cc_path} has only {len(recomp_entries)} simpsons_recomp.*.cpp entries "
            f"(expected >= {expected_min_tus}); ensure CMAKE_EXPORT_COMPILE_COMMANDS=ON "
            f"at the top-level CMakeLists.txt"
        )
        # Also inspect build.ninja if present so the exact missing flags are visible.
        ninja_path = build_dir / "build.ninja"
        if ninja_path.is_file():
            ninja_txt = ninja_path.read_text(encoding="utf-8", errors="replace")
            m = re.search(
                r"build [^\n]*simpsons_recomp\.0\.cpp[^\n]*\n(?:  [^\n]*\n)+",
                ninja_txt,
            )
            if m:
                flags_m = re.search(r"^\s*FLAGS\s*=\s*(.*)$", m.group(0), re.M)
                if flags_m:
                    tokens = set(_split_command(flags_m.group(1)))
                    missing = [f for f in REQUIRED_RECOMP_FLAGS if f not in tokens]
                    if missing:
                        errors.append(
                            f"build.ninja simpsons_recomp.0.cpp missing flags: {', '.join(missing)}"
                        )
        return errors

    missing_summary: dict[str, int] = {f: 0 for f in REQUIRED_RECOMP_FLAGS}
    sample_failures: list[str] = []
    for entry in recomp_entries:
        if "arguments" in entry:
            tokens = set(entry["arguments"])
        else:
            tokens = set(_split_command(entry.get("command", "")))
        missing = [f for f in REQUIRED_RECOMP_FLAGS if f not in tokens]
        if missing:
            for f in missing:
                missing_summary[f] += 1
            if len(sample_failures) < 5:
                name = pathlib.Path(entry["file"]).name
                sample_failures.append(f"{name}: missing {', '.join(missing)}")

    if any(missing_summary.values()):
        counts = ", ".join(
            f"{flag} ({cnt}/{len(recomp_entries)} TUs)"
            for flag, cnt in missing_summary.items()
            if cnt
        )
        errors.append(f"Recompiled TUs missing required compiler flags: {counts}")
        errors.extend(f"  e.g. {s}" for s in sample_failures)

    return errors


def check_xex_identity(xex_path: pathlib.Path, expected: dict) -> list[str]:
    errors: list[str] = []
    if not xex_path.is_file():
        return [f"XEX not found: {xex_path}"]
    data = xex_path.read_bytes()
    actual_size = len(data)
    actual_sha = hashlib.sha256(data).hexdigest()
    if actual_size != expected["size_bytes"]:
        errors.append(
            f"XEX size mismatch: got {actual_size}, expected {expected['size_bytes']}"
        )
    if actual_sha.lower() != expected["sha256"].lower():
        errors.append(
            f"XEX SHA-256 mismatch: got {actual_sha}, expected {expected['sha256']}"
        )
    return errors


def main() -> int:
    parser = argparse.ArgumentParser(description="T0 static & build accuracy gates")
    default_repo = pathlib.Path(__file__).resolve().parents[2]
    parser.add_argument("--repo", type=pathlib.Path, default=default_repo)
    parser.add_argument(
        "--metrics",
        type=pathlib.Path,
        default=default_repo / "tools" / "bench" / "accuracy_metrics.json",
    )
    parser.add_argument(
        "--build",
        type=pathlib.Path,
        default=None,
        help="Build directory containing compile_commands.json to verify recomp flags",
    )
    parser.add_argument(
        "--check-xex",
        action="store_true",
        help="Verify extracted/default.xex identity against accuracy_metrics.json",
    )
    parser.add_argument(
        "--xex",
        type=pathlib.Path,
        default=None,
        help="Override path to default.xex (implies --check-xex)",
    )
    parser.add_argument(
        "--print-metrics",
        action="store_true",
        help="Print current measured ratchet metrics as JSON",
    )
    args = parser.parse_args()

    repo = args.repo.resolve()
    metrics_data = json.loads(args.metrics.read_text(encoding="utf-8"))
    ratchets = metrics_data["ratchets"]
    measured = measure_ratchets(repo)

    if args.print_metrics:
        print(json.dumps(measured, indent=2))

    failures: list[str] = []
    improvements: list[str] = []

    for key, limit in ratchets.items():
        actual = measured[key]
        if actual > limit:
            failures.append(f"Ratchet regression: {key} = {actual} > baseline {limit}")
        elif actual < limit:
            improvements.append(f"Ratchet improved: {key} = {actual} < baseline {limit}")

    if args.build is not None:
        failures.extend(check_compile_flags(args.build.resolve()))

    if args.check_xex or args.xex is not None:
        xex_path = args.xex or (repo / "extracted" / "default.xex")
        failures.extend(check_xex_identity(xex_path, metrics_data["xex_identity"]))

    print("T0 Accuracy Gates:")
    for key, actual in measured.items():
        limit = ratchets[key]
        status = "FAIL" if actual > limit else "OK"
        print(f"  [{status}] {key}: {actual} (limit <= {limit})")
    if args.build is not None:
        flag_ok = not any("flag" in f.lower() or "compile_commands" in f.lower() for f in failures)
        print(f"  [{'OK' if flag_ok else 'FAIL'}] recomp compile flags ({args.build})")
    if args.check_xex or args.xex is not None:
        xex_ok = not any("xex" in f.lower() for f in failures)
        print(f"  [{'OK' if xex_ok else 'FAIL'}] XEX identity")

    for note in improvements:
        print(f"  NOTE: {note} (update {args.metrics.name} in this PR)")

    if failures:
        print("\nFAILURES:", file=sys.stderr)
        for msg in failures:
            print(f"  - {msg}", file=sys.stderr)
        return 1

    print("All T0 gates passed.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
