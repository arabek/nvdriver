#!/usr/bin/env python3
"""Compile exact shipped NV_MEMORY_ALLOCATION_PARAMS ABI assertions."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_ANALYSIS_ROOT = Path('/home/geodd/nvidia-driver/analysis-580.178.04')
FIELDS = {'owner': 0, 'type': 4, 'flags': 8, 'width': 12, 'height': 16,
          'pitch': 20, 'attr': 24, 'attr2': 28, 'format': 32, 'comprCovg': 36,
          'zcullCovg': 40, 'rangeLo': 48, 'rangeHi': 56, 'size': 64,
          'alignment': 72, 'offset': 80, 'limit': 88, 'address': 96,
          'ctagOffset': 104, 'hVASpace': 108, 'internalflags': 112,
          'tag': 116, 'numaNode': 120}


def find_sdk_include_dir() -> Path:
    candidates: list[Path] = []
    for env_name in ('NV_RS_OPEN_GPU_SRC', 'OPEN_GPU_ROOT'):
        val = os.environ.get(env_name)
        if val:
            base = Path(val)
            candidates.extend([
                base / 'src/common/sdk/nvidia/inc',
                base / 'common/sdk/nvidia/inc',
                base,
            ])
    analysis = Path(os.environ.get('NV_RS_ANALYSIS_ROOT', str(DEFAULT_ANALYSIS_ROOT)))
    candidates.append(analysis / 'reference/open-gpu-kernel-modules-580.178.04/src/common/sdk/nvidia/inc')
    for candidate in candidates:
        if (candidate / 'nvos.h').is_file():
            return candidate.resolve()
    raise SystemExit(
        'Cannot find 580.178.04 SDK header nvos.h. '
        'Set NV_RS_OPEN_GPU_SRC or OPEN_GPU_ROOT to an open-gpu-kernel-modules-580.178.04 '
        'checkout, or NV_RS_ANALYSIS_ROOT to the analysis directory containing reference/.'
    )


def main() -> None:
    inc = find_sdk_include_dir()
    source = '#include <stddef.h>\n#include "nvos.h"\n'
    source += '_Static_assert(sizeof(NV_MEMORY_ALLOCATION_PARAMS)==128,"size");\n'
    source += ''.join(
        f'_Static_assert(offsetof(NV_MEMORY_ALLOCATION_PARAMS,{field})=={offset},"{field}");\n'
        for field, offset in FIELDS.items()
    )
    results = []
    with tempfile.TemporaryDirectory(prefix='nv-rs-sysmem-abi-') as directory:
        cfile = Path(directory) / 'layout.c'
        cfile.write_text(source, encoding='utf-8')
        for abi, flag in [('x86_64', '-m64'), ('i386', '-m32')]:
            command = [
                'cc', flag, '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-I', str(inc), '-c', str(cfile), '-o', str(Path(directory) / (abi + '.o')),
            ]
            subprocess.run(command, check=True, capture_output=True, text=True)
            results.append({'abi': abi, 'status': 'passed'})
    report = {'header': str(inc / 'nvos.h'), 'size': 128, 'offsets': FIELDS, 'compiler_checks': results}
    out = ROOT / 'reports/system-memory-abi.json'
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(report, indent=2) + '\n', encoding='utf-8')
    print('NV_MEMORY_ALLOCATION_PARAMS: native and i386 layouts passed')


if __name__ == '__main__':
    main()
