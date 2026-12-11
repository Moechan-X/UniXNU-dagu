#!/usr/bin/env python3
"""Compile the self-contained dagu boot-progress diagnostic against the exact
ABI of this kernel build. Mirrors the sheng recipe (compile record of
startup.o) but emits libDaguBP.a for XNU_EXTRA_LD_ARCHIVES instead of the
gated BOOT_PROGRESS route. Runs inside `unixnu release` kernel archives."""
import hashlib
import json
import os
import pathlib
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/boot-progress'
OUT.mkdir(parents=True, exist_ok=True)

record_path = ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/osfmk/DEVELOPMENT/startup.o.json'
if not record_path.is_file():
    raise SystemExit(f'missing compile record: {record_path}')
record = json.loads(record_path.read_text().strip().rstrip(','))

source = ROOT / 'scripts/dagu-boot-progress/BootProgress.c'
obj = OUT / 'BootProgress.o'

command = []
args = record['arguments']
i = 0
while i < len(args):
    arg = args[i]
    if arg == record['file']:
        command.append(str(source))
    elif arg in ('-o', '-MF', '-MT', '-MJ'):
        if arg == '-o':
            command += ['-o', str(obj)]
        i += 1
    elif arg == '-Xclang' and i + 1 < len(args) and args[i + 1].startswith('-W'):
        i += 1
    elif arg == '-D' and i + 1 < len(args) and args[i + 1].startswith('XNU_BOOT_PROGRESS='):
        i += 1
    elif not arg.startswith(('-W', '-DXNU_BOOT_PROGRESS=')):
        command.append(arg)
    i += 1

command += ['-DXNU_DAGU_BP=1', '-mgeneral-regs-only', '-Wall', '-Wextra', '-Werror',
            '-Wno-unused-parameter']

subprocess.run(command, cwd=record['directory'], check=True, timeout=180)
(OUT / 'compile-command.json').write_text(json.dumps(command, indent=2) + '\n')

archive = OUT / 'libDaguBP.a'
archive.unlink(missing_ok=True)
for attempt in (['xcrun', 'ar'], ['ar']):
    try:
        subprocess.run(attempt + ['rcs', str(archive), str(obj)], check=True, timeout=60)
        break
    except (subprocess.CalledProcessError, FileNotFoundError):
        continue
else:
    raise SystemExit('no usable ar')

(OUT / 'build-report.json').write_text(json.dumps({
    'source_sha256': hashlib.sha256(source.read_bytes()).hexdigest(),
    'object_sha256': hashlib.sha256(obj.read_bytes()).hexdigest(),
    'archive_sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
    'hardware_execution': False,
}, indent=2) + '\n')
print('PASS: dagu boot-progress archive', archive)
