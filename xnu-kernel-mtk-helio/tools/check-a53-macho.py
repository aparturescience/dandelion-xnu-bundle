#!/usr/bin/env python3
"""Screen thin ARM64 Mach-O files for common instructions newer than ARMv8.0-A."""

import argparse
import concurrent.futures
import os
import re
import subprocess
import sys
from pathlib import Path


RULES = {
    "PAN": re.compile(r"\b(?:mrs|msr)\s+[^,]*\bpan\b", re.I),
    "LSE": re.compile(r"\b(?:cas|swp|ldadd|ldclr|ldeor|ldset|ldsmax|ldsmin|ldumax|ldumin)[a-z0-9]*\b", re.I),
    "RCpc": re.compile(r"\b(?:ldapr|stlur)[a-z0-9]*\b", re.I),
    "PointerAuth": re.compile(r"\b(?:pac[a-z0-9]*|aut[a-z0-9]*|braa|brab|blraa|blrab|retaa|retab|eretaa|eretab)\b", re.I),
    "BTI": re.compile(r"\bbti\b", re.I),
    "MTE": re.compile(r"\b(?:addg|subg|irg|gmi|ldg|stg|stzg|st2g)\b", re.I),
    "RDM": re.compile(r"\b(?:sqrdmlah|sqrdmlsh)[a-z0-9]*\b", re.I),
    "DotProd": re.compile(r"\b(?:sdot|udot|usdot|sudot)[a-z0-9]*\b", re.I),
    "FP16v8.2": re.compile(r"\b(?:fmlal2?|fmlsl2?|fcvtl2|fcvtn2)\b", re.I),
    "SVE/SME": re.compile(r"\b(?:ptrue|pfalse|while(?:lo|ls|lt|le|hi|hs|ge|gt|ne)|rdsvl|addvl|addpl|ld1[bhdw]|st1[bhdw]|smstart|smstop|zero)\b", re.I),
}


def arm64_macho(path: Path) -> bool:
    try:
        with path.open("rb") as f:
            head = f.read(8)
        # 64-bit little-endian Mach-O, CPU_TYPE_ARM64.
        return len(head) == 8 and head[:4] == b"\xcf\xfa\xed\xfe" and int.from_bytes(head[4:8], "little") == 0x0100000C
    except (OSError, PermissionError):
        return False


def scan_one(path: Path, objdump: str):
    proc = subprocess.Popen(
        [objdump, "--disassemble", "--no-show-raw-insn", str(path)],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
        text=True,
        errors="replace",
    )
    hits = []
    for line in proc.stdout:
        # Instructions appear after the address colon; ignore symbol names and headers.
        match = re.match(r"\s*[0-9a-f]+:\s*(.*)", line, re.I)
        if match:
            instruction = match.group(1).split("<", 1)[0].strip()
            for name, rule in RULES.items():
                if rule.search(instruction):
                    hits.append((name, instruction))
    returncode = proc.wait()
    if returncode:
        return (str(path), "OBJDUMP_ERROR", f"llvm-objdump exited with status {returncode}")
    if hits:
        return (str(path), "HITS", hits)
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("roots", nargs="+", type=Path)
    ap.add_argument("--objdump", required=True, help="Path to LLVM llvm-objdump")
    ap.add_argument("--jobs", type=int, default=4)
    args = ap.parse_args()
    files = []
    for root in args.roots:
        for base, dirs, names in os.walk(root, followlinks=False):
            dirs[:] = [d for d in dirs if not Path(base, d).is_symlink()]
            for name in names:
                p = Path(base, name)
                if arm64_macho(p):
                    files.append(p)
    print(f"Scanning {len(files)} thin ARM64 Mach-O files", flush=True)
    hits = 0
    errors = 0
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as pool:
        futures = [pool.submit(scan_one, p, args.objdump) for p in files]
        for i, future in enumerate(concurrent.futures.as_completed(futures), 1):
            result = future.result()
            if result:
                path, kind, detail = result
                if kind == "HITS":
                    hits += 1
                    for category, line in detail:
                        print(f"HIT\t{category}\t{path}\t{line}")
                else:
                    errors += 1
                    print(f"ERROR\t{path}\t{detail}")
            if i % 200 == 0:
                print(f"Progress: {i}/{len(files)}", flush=True)
    print(f"Summary: {len(files)} files, {hits} files with candidates, {errors} disassembly errors")
    return 1 if hits or errors else 0


if __name__ == "__main__":
    sys.exit(main())
